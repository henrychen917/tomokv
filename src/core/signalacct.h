// IO-tenure wall-time accounting shared by IoLoop, Server and shutdown reporting. Each tenure
// owns [begin_ns,end_ns) of one IO loop invocation. Consecutive cuts include prologue,
// submit/reap, sweep and continue edges; the final cut precedes read-local teardown, close
// draining and persistence shutdown. EX tenures and those teardown operations are outside this
// interval. Owner-local busy plus idle must equal the elapsed interval; invalid cuts abort.

#pragma once

#include <array>
#include <vector>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include "signal.h"

namespace tomo {

// Cold, per-tenure evidence. entry/exit are independent CLOCK_MONOTONIC samples
// bracketing the accounting cuts; neither wall denominator is busy+idle. Nanosecond
// integers have no rounding. Allowed outer residual is exactly the measured bracket
// width (begin-entry)+(exit-end); the inner residual must be zero.
struct IoTenureRecord {
    uint64_t entry_ns = 0, begin_ns = 0, end_ns = 0, exit_ns = 0;
    uint64_t busy_ns = 0, idle_ns = 0;
    uint64_t did_submit = 0, sweep_submit = 0, park = 0;
    bool role_exit = false, stopped = false;
};

// Contract: Server owns this cold array of vectors. Each physical IO appends its record at
// tenure exit; shutdown reads after worker joins. Callers provide tid < Threads and serialize
// access to each row; there is no internal publication fence. push_back may allocate and throw.
// Keeping history separate avoids adding fields to each IoLoop or ThreadCtx.
template <size_t Threads>
class IoTenureHistory {
public:
    __attribute__((noinline)) void append(uint32_t tid, const IoTenureRecord& record) {
        rows_[tid].push_back(record);
    }
    const std::vector<IoTenureRecord>& rows(uint32_t tid) const { return rows_[tid]; }

private:
    std::array<std::vector<IoTenureRecord>, Threads> rows_;
};

struct IoAccountingClock {
    static uint64_t now() { return now_ns(); }
};

// Contract: one IO loop invocation owns this stack state and its LoopSignals reference. pass
// returns the clock used by cron, age stamps and depth sampling; it books the complete elapsed
// interval at the 100us window cadence shared with ThreadCtx::sample_depth, which is shorter
// than the controller window. It does not extrapolate uneven passes or parked time from a
// sampled turn. Call finish exactly once to flush the remainder before teardown. Decreasing
// time/counters, idle beyond elapsed time, overflow or a second finish abort. No internal
// allocation or cross-thread publication occurs; Server separately records the returned value.
// WindowNs=0 provides eager test/control accounting; production uses the default.
template <class Clock = IoAccountingClock, uint64_t WindowNs = 100000>
class IoTenure {
public:
    __attribute__((noinline)) explicit IoTenure(LoopSignals& sig) : sig_(sig) {
        record_.entry_ns = Clock::now();
        cut_ = record_.begin_ns = Clock::now();
        if (cut_ < record_.entry_ns) invalid();
        busy_begin_ = sig_.busy_ns;
        idle_cut_ = idle_begin_ = sig_.idle_ns;
    }
    IoTenure(const IoTenure&) = delete;
    IoTenure& operator=(const IoTenure&) = delete;

    uint64_t pass() {
        const uint64_t next = Clock::now();
        if (__builtin_expect(next >= publish_at_, false)) {
            account(next);
            publish_at_ = next + WindowNs;
        }
        return next;
    }

    __attribute__((noinline)) IoTenureRecord finish(bool role_exit, bool stopped) {
        if (finished_) invalid();
        const uint64_t end = Clock::now();
        account(end);  // exactly one final partial interval, even zero passes
        record_.end_ns = end;
        record_.exit_ns = Clock::now();  // independent endpoint, never a counter-derived wall
        if (record_.exit_ns < end) invalid();
        record_.busy_ns = sig_.busy_ns - busy_begin_;
        record_.idle_ns = sig_.idle_ns - idle_begin_;
        record_.role_exit = role_exit;
        record_.stopped = stopped;
        finished_ = true;
        return record_;
    }

#ifdef TOMO_SIGNALACCT_WITNESS
    // Witness-build counters; these stores are absent without TOMO_SIGNALACCT_WITNESS.
    void did_submit() { ++record_.did_submit; }
    void sweep_submit() { ++record_.sweep_submit; }
    void park() { ++record_.park; }
#endif

private:
    [[noreturn]] static void invalid() {
        std::fputs("invalid IO accounting cuts/counters\n", stderr);
        std::abort();
    }
    // Keep conservation checks and the shared-counter store out of ordinary passes. The
    // noinline boundary limits accounting code and register lifetimes around
    // recv/dispatch/send.
    __attribute__((noinline)) void account(uint64_t next) {
        const uint64_t idle = sig_.idle_ns;
        // CLOCK_MONOTONIC and owner-only counters never reset. uint64 nanoseconds
        // last 584 years; wrap is nevertheless an error, not a negative clamp.
        if (__builtin_expect(next < cut_ || idle < idle_cut_, false)) invalid();
        const uint64_t elapsed = next - cut_;
        const uint64_t asleep = idle - idle_cut_;
        if (__builtin_expect(asleep > elapsed, false)) invalid();
        const uint64_t busy = elapsed - asleep;
        if (__builtin_expect(sig_.busy_ns > std::numeric_limits<uint64_t>::max() - busy, false))
            invalid();
        // BUGS9 (TSAN): Server::lb_fold_signals samples this owner-only counter with a relaxed
        // load; a relaxed store is the same mov on x86-64 and makes the sample well-defined.
        __atomic_store_n(&sig_.busy_ns, sig_.busy_ns + busy, __ATOMIC_RELAXED);
        idle_cut_ = idle;
        cut_ = next;
    }

    LoopSignals& sig_;
    uint64_t cut_, idle_cut_, busy_begin_, idle_begin_;
    uint64_t publish_at_ = 0;  // publish the entry/prologue at the first pass
    IoTenureRecord record_;
    bool finished_ = false;
};

}  // namespace tomo
