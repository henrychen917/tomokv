// Two real threads share a production task lane. Each pop races the producer's
// subscribe / blocked / recheck, followed by a forced consumption of that slot.
#include "src/core/thread.h"
#include <barrier>
#include <cstdio>
#include <string_view>
#include <thread>

using namespace tomo;
static void check(bool ok, const char* why) {
    if (ok) return;
    std::fprintf(stderr, "FAIL %s\n", why);
    std::exit(1);
}

template<bool no_fences, class Worker>
void race(Worker& src, Worker& dst) {
    if constexpr (requires { dst.want_task_room(src, 1); src.take_task_room(); }) {
        constexpr unsigned steps = 20000;
        std::barrier turn(2);
        auto push = [&] { check(dst.post_task_quiet(0, {}, src.sig()), "fill"); };
        auto pop = [&] {
            check(dst.template drain_tasks_unmasked_capped<false, 1>([](const Task&){}) == 1,
                  "pop exactly one");
        };
        const auto k = dst.task_free_slots(0);
        for (unsigned i = 0; i < k; ++i) push();
        std::thread consumer([&] {
            for (unsigned i = 0; i < steps; ++i) {
                turn.arrive_and_wait();
                if constexpr (no_fences) {
                    Task t;
                    check(dst.task_line().pop_unretired(0, t), "control pop");
                    dst.task_line().retire(0);
                    dst.publish_task_room(0);  // deliberately omit the retirement fence
                } else pop();
                turn.arrive_and_wait();
            }
        });
        unsigned rechecks = 0, signals = 0;
        for (unsigned i = 0; i < steps; ++i) {
            turn.arrive_and_wait();
            dst.want_task_room(src, 1);
            // Without arm_blocked's fence the two stores can both go unseen.
            // This harness has no ring. Only the durable changed bit is observed.
            if constexpr (!no_fences) src.arm_blocked();
            const bool ready = dst.task_free_slots(0) >= 1;
            turn.arrive_and_wait();
            const bool changed = src.take_task_room();
            check(ready || changed, "lost last-slot wake");
            rechecks += ready;
            signals += changed;
            src.clear_blocked();
            dst.clear_task_room(0);
            push();
            check(!dst.task_free_slots(0), "consumed last slot");
        }
        consumer.join();
        if constexpr (no_fences) {
            std::fputs("INCONCLUSIVE no store-buffering witness\n", stderr);
            std::exit(2);
        }
        dst.want_task_room(src, 2);
        src.arm_blocked();
        pop();
        check(!src.take_task_room(), "early two-slot wake");
        pop();
        check(src.take_task_room(), "second release did not wake");
        dst.clear_task_room(0);
        src.clear_blocked();
        std::printf("PASS room steps=%u rechecks=%u signals=%u threshold=2\n",
                    steps, rechecks, signals);
    } else check(false, "no lane-space subscription");
}

// Use production lanes, including a one-slot H-only control whose physical
// stride must still isolate neighboring producer cache lines.
static void geometry() {
    for (uint32_t workers : {1, 8, 48, 64, 128}) {
        for (uint32_t shards : {1, 16, 128, 256}) {
            auto k = task_lane_slots(workers, shards);
            check(k == std::bit_ceil(std::max(shards, workers *
                      std::numeric_limits<uint32_t>::digits)), "gather geometry");
            for (auto slots : {k, std::bit_ceil(shards)}) {
                MaskedSpscArray<Task, kMaxThreads> queue;
                check(queue.init_local_fused(workers, slots), "runtime geometry");
                check(queue.total_slots() == workers * std::max<size_t>(slots, kCacheLine / sizeof(Task)),
                      "single bank with independent stride");
                const auto producer = workers - 1;
                check(queue.capacity(producer) == slots, "logical capacity");
                check(!queue.reserve_fresh(producer, slots), "fresh cannot spend floor");
                check(queue.reserve_fresh(producer, slots - 1), "fresh leaves exact floor");
                check(!queue.reserve_fresh(producer, slots - 1), "prior reservation counted");
                check(queue.producer_free_slots(producer) == slots - 1, "refusal consumes nothing");
                queue.cancel_reservation(producer, 1);
                for (unsigned cycle = 0; cycle < 2; ++cycle) {
                    for (unsigned i = 0; i < slots; ++i)
                        check(queue.push(producer, Task{nullptr, i, 0, nullptr}), "burst");
                    check(!queue.push(producer, {}) && !queue.reserve(producer, 1), "full");
                    Task task;
                    for (unsigned i = 0; i < slots; ++i) {
                        check(queue.pop(producer, task) && task.op_id == i, "masked FIFO");
                        queue.retire(producer);
                    }
                    check(queue.all_quiesced() && queue.producer_free_slots(producer) == slots,
                          "quiet and rearmed");
                }
            }
        }
    }
    check(!task_lane_slots(0, 1) && !task_lane_slots(UINT32_MAX, 1) &&
          !task_lane_slots(1, 0) && !task_lane_slots(8, UINT32_MAX), "invalid geometry");
    std::puts("PASS geometry shapes=20 arms=2 bursts=2");
}

int main(int argc, char** argv) {
    const bool control = argc == 2 && std::string_view(argv[1]) == "no-fences";
    check(argc == 1 || control, "usage [no-fences]");
    if (!control) geometry();
    ThreadCtx src, dst;
    src.init(0, Role::Ifid, 2, 0);
    dst.init(1, Role::Ifid, 2, 0);
    check(src.init_task_inbox_local_fused() && dst.init_task_inbox_local_fused(), "mesh");
    if (control) race<true>(src, dst);
    else race<false>(src, dst);
}
