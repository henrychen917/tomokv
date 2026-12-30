// Sleeping on a step of another worker (docs/ARCHITECTURE.md, "Waiting for another worker").
//
// A command over several workers waits at each of them: for the arrival of the others, for a claim
// of an older unit, for a decision. Such a task is no work for the worker that holds it. A worker
// with nothing else to do sleeps, and whoever takes the step wakes it.
//
// The sleeper sets its bit and then looks at its tasks once more. The other worker takes the step
// and then looks at the bits. Each has a full fence in between, so one of the two sees the other.
// Two words for all workers, written only around such a sleep.
#pragma once
#include "../base/geometry.h"
#include "idle_policy.h"
#include <algorithm>
#include <atomic>
#include <cstdint>

namespace tomo {
struct alignas(64) StepSleepers {
    static_assert(kMaxThreads == 128);
    std::atomic<uint64_t> bits[2]{};

    void enter(uint32_t worker) {
        bits[worker >> 6].fetch_or(uint64_t{1} << (worker & 63), std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }
    void leave(uint32_t worker) {
        bits[worker >> 6].fetch_and(~(uint64_t{1} << (worker & 63)), std::memory_order_relaxed);
    }
    // Asked after the step.
    bool any() const {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        return bits[0].load(std::memory_order_relaxed) | bits[1].load(std::memory_order_relaxed);
    }
};

// From the look before a sleep to the end of the pass, or of the check that a timer return starts.
struct StepSleep {
    StepSleepers& line;
    IdleStats& idle;
    uint32_t worker;
    StepSleep(StepSleepers& sleepers, IdleStats& stats, uint32_t id, bool waits)
        : line(sleepers), idle(stats), worker(id) {
        if (!waits) return;
        line.enter(worker);
        idle.step_line = true;
    }
    ~StepSleep() {
        if (idle.audit_state() == IdleStats::Off) leave(line, idle, worker);
    }
    StepSleep(const StepSleep&) = delete;
    StepSleep& operator=(const StepSleep&) = delete;
    static void leave(StepSleepers& line, IdleStats& idle, uint32_t worker) {
        if (!idle.step_line) return;
        idle.step_line = false;
        line.leave(worker);
    }
};

// How long a worker with nothing else to do stays awake for the commands that wait here for a step
// of another worker (docs/design/sleep-and-wakeup.md, "Awake for those who wait"). If it slept, the
// step would have to wake it, and every one of them would wait for that too. Time of the worker and
// time of a command count the same: until the step comes it looks for as long as the wake-up would
// cost them together, and sleeps after that. If they stand in one line, that is at most twice the
// better of the two choices.
struct AwakeSpell {
    uint64_t until = 0;  // the end of a spell; 0: none
    uint64_t left = 0;   // of this wait's time, when other work came in between
    uint64_t cost = 0;   // of a wake-up in ns, from the bell to the first look; 0: none measured yet
    uint32_t ended = 0;  // waits that were over when this one began
    bool waiting = false;

    // One that took unusually long (another program had the CPU) counts as twice the usual at most.
    void woken(uint64_t took) {
        cost = cost ? cost - cost / 8 + std::min(took, 2 * cost) / 8 : took;
    }
    // The look at everything has found nothing. False: sleep.
    bool begin(uint64_t now, uint64_t commands, uint32_t waits_ended) {
        if (until)
            left = 0;  // this wait has had its time
        else if (!waiting || ended != waits_ended)
            left = commands * cost;  // another wait
        waiting = commands != 0;
        ended = waits_ended;
        until = waiting && left ? now + left : 0;
        return until != 0;
    }
    bool on(uint64_t now) const { return now < until; }
    void worked(uint64_t now) {
        if (!until) return;
        left = until > now ? until - now : 0;
        until = 0;
    }
};

// The test that sent a multi-key task back to wait says here whether it waits for such a step. Any
// other wait has nobody who would wake the worker, and keeps it awake.
inline constinit thread_local bool step_wait_known = false;
// Set while the worker looks at every waiting task for the last time before it sleeps.
inline constinit thread_local bool step_look_last = false;
struct LastLook {
    LastLook() { step_look_last = true; }
    ~LastLook() { step_look_last = false; }
};

// For a refusal whose end is no step of a unit and has no name on it: a commit closes and the
// watermark can pass its ticket, a read point from before has ended. A task that needs it enters its
// worker here in the last look and looks once more. Whoever makes it true takes the line and rings all
// in it. So nobody has to leave the line, and as long as nobody waits it costs him two loads.
struct alignas(64) WaitLine {
    std::atomic<uint64_t> bits[2]{};

    void enter(uint32_t worker) {
        bits[worker >> 6].fetch_or(uint64_t{1} << (worker & 63), std::memory_order_seq_cst);
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }
    // Asked behind the news, which was written with or before a locked instruction (fence_beside_rmw).
    bool any() const {
        return bits[0].load(std::memory_order_relaxed) | bits[1].load(std::memory_order_relaxed);
    }
    template <class Ring>
    void take(Ring&& ring) {
        for (uint32_t word = 0; word < 2; ++word)
            for (uint64_t left = bits[word].exchange(0, std::memory_order_seq_cst); left; left &= left - 1)
                ring(word * 64 + static_cast<uint32_t>(__builtin_ctzll(left)));
    }
};
}  // namespace tomo
