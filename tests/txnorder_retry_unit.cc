// Compare the intrusive owner lanes with PRE's deque over scheduling events.
#include "src/cmd/txn_retry_queue.h"
#include <algorithm>
#include <cstdio>
#include <deque>
#include <random>
using namespace tomo;
namespace {
void need(bool value) {
    if (!value) std::abort();
}
}
int main() {
    TxnRetryQueues queues, foreign;
    std::array<MultiOwnerRetryNode, 128> nodes;
    std::deque<Task> reference;
    unsigned fast = 0;
    std::mt19937_64 random(0x3700b51d7);
    auto enqueue = [&](unsigned id, bool soon) {
        Task task{nullptr, id, static_cast<int32_t>(id), nullptr};
        queues.enqueue(nodes[id], task, soon);
        if (soon)
            reference.insert(reference.begin() + fast++, task);
        else
            reference.push_back(task);
    };
    auto promote = [&](unsigned id) {
        queues.promote(nodes[id]);
        for (unsigned i = fast; i < reference.size(); ++i)
            if (reference[i].op_id == id) {
                std::rotate(reference.begin() + fast, reference.begin() + i,
                            reference.begin() + i + 1);
                ++fast;
                break;
            }
    };
    uint64_t polls = 0, promotions = 0;
    for (unsigned step = 0; step < 1000000; ++step) {
        const unsigned id = random() % nodes.size();
        if (step % 3 == 0) {
            if (!nodes[id].lane.load()) enqueue(id, random() & 1);
        } else if (step % 3 == 1) {
            promote(id);
            ++promotions;
            // After shard migration an old-owner queued fragment is not locally
            // promotable. The new owner must not touch its old-owner links.
            foreign.promote(nodes[id]);
            need(foreign.empty());
        } else if (!reference.empty()) {
            const unsigned prefix = fast;
            const bool rotate = reference.size() > prefix;
            Task rotation{};
            if (rotate) {
                rotation = queues.pop(false);
                need(rotation.op_id == reference[prefix].op_id);
                reference.erase(reference.begin() + prefix);
            }
            auto execute = [&](const Task& t) {
                ++polls;
                // Execution can synchronously promote another fragment or return
                // either kind of retry. Neither may be polled twice in this pass.
                promote(random() % nodes.size());
                if (random() & 1) enqueue(t.op_id, random() & 1);
            };
            for (unsigned i = 0; i < prefix; ++i) {
                if (random() & 1) {
                    auto& head = *queues.fast_head;
                    need(head.task.op_id == reference.front().op_id);
                    queues.make_runnable(head);
                    queues.rotate_fast();
                    need(!head.runnable && !queues.ready_head && !queues.ready_tail);
                    need(queues.fast_tail == &head && head.lane.load() == &queues);
                    std::rotate(reference.begin(), reference.begin() + 1, reference.begin() + fast);
                    continue;
                }
                const Task task = queues.pop(true);
                need(task.op_id == reference.front().op_id);
                reference.pop_front();
                --fast;
                execute(task);
            }
            if (rotate) execute(rotation);
        }
        need(queues.count == reference.size() && queues.fast_count == fast);
    }
    while (queues.fast_head) queues.pop(true);
    while (queues.rotation_head) queues.pop(false);
    // A forwarding handoff publishes unlinked before the new owner may enqueue.
    queues.enqueue(nodes[0], Task{nullptr, 9, 0, nullptr}, false);
    const Task task = queues.pop(false);
    foreign.enqueue(nodes[0], task, false);
    queues.promote(nodes[0]);
    need(queues.empty());
    foreign.promote(nodes[0]);
    need(foreign.fast_count == 1);
    need(foreign.pop(true).op_id == 9 && foreign.empty());
    // One owner's third list, two shards. The old poll prefix must be unchanged.
    TxnRetryLine left, right;
    auto stand = [&](int id, int sid, bool soon) {
        queues.stand(nodes[id], Task{nullptr, uint64_t(id), int16_t(sid), nullptr}, soon,
                     sid ? right : left);
    };
    stand(0, 0, false);
    stand(1, 0, true);
    stand(2, 0, false);
    stand(3, 1, true);
    stand(4, 1, false);
    need(!queues.empty() && !queues.count && !queues.fast_count && !queues.ready_head);
    need(queues.lines == &right && right.next == &left && left.prev == &right);
    foreign.make_runnable(nodes[1]);
    need(foreign.empty() && nodes[1].line == &left);
    queues.make_runnable(nodes[1]);  // middle, used to be fast
    queues.make_runnable(nodes[1]);  // a second key in the same unit
    need(queues.fast_count == 1 && queues.pop_runnable().op_id == 1 && !queues.ready_head);
    need(left.head == &nodes[0] && left.head->next == left.tail && left.tail->prev == left.head);
    queues.poll_again(right);        // first blind record, only that shard
    need(!right.head && !right.lane && queues.lines == &left && !left.prev && !left.next);
    need(queues.count == 2 && queues.pop(true).op_id == 3 && queues.pop(false).op_id == 4);
    queues.promote(nodes[2]);        // wounded, even away from the head
    need(queues.pop(true).op_id == 2 && left.head == left.tail && !left.head->next);
    queues.poll_again(left);         // stale route
    const auto moved = queues.pop(false);
    need(moved.op_id == 0 && queues.empty() && !queues.joined && !left.lane);
    foreign.stand(nodes[0], moved, true, left);
    queues.make_runnable(nodes[0]);
    need(queues.empty() && !foreign.count);
    foreign.make_runnable(nodes[0]);
    need(foreign.pop_runnable().op_id == 0 && foreign.empty());
    std::puts("PASS third list, two shards, repeated promotion, cancellation and move");
    need(polls > 100000 && promotions > 100000);
    std::printf("retry events=1000000 polls=%llu promotions=%llu mismatches=0 migration=pass\n",
                (unsigned long long)polls, (unsigned long long)promotions);
}
