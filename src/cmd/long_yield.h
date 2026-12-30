// Owner-only BITCOUNT continuation hook. Only the study executor installs it;
// child Ops in scripts/transactions do not match the public ROB slot.
#pragma once
#include <cstdint>
#include <cstddef>
#include "../core/slice_target.h"
#include "long_work.h"
#include <string>
#include <vector>
namespace tomo {
class Op;
class Shard;
struct ScanYieldState {
    uint64_t cursor = 0;
    uint64_t key_limit = 0;
    uint64_t progress[2]{}; // Owner-private cumulative homes and slots.
    uint64_t examined = 0;  // keys of the database seen so far: the call ends at COUNT of them
    uint32_t remaining = 0, limit = 0; // COUNT; homes of the next slice
    // The ROB keeps the original arguments pinned through the last slice.
    // Index zero means omitted. A supplied TYPE may have a zero-byte operand.
    uint32_t type_arg = 0;
    std::string match;
    std::vector<std::string> keys;
};
// Owner-only; no table pointer survives a sub-step. Returns true at a boundary.
bool long_yield_scan_step(Shard&, Op&, ScanYieldState&);
void long_yield_scan_reply(Op&, const ScanYieldState&);
// Thrown by a reader that finds a long read while it runs inside a plain run of the owner
// (ExLoop::execute_points), which has no test after a handler; the run catches it and captures the
// command. The work itself waits in long_yield_hook.request.
struct LongRead {};
struct LongRequest {
    slices::Kind first;
    LongWork work;
    uint64_t units = 0;  // about how many it will take, in units of `first`: for its place among the paused
};
struct LongYieldHook {
    Op* op = nullptr;
    Op* scan_op = nullptr;
    uint32_t scan_limit = 0;
    void (*scan_start)(void*, Shard&, Op&, ScanYieldState&&) = nullptr;
    void* context = nullptr;
    void (*start)(void*, Shard&, Op&, const char*, uint32_t, int64_t, int64_t, bool, bool) = nullptr;
    void (*work)(void*, Op&, LongRequest&&) = nullptr;
    // A reader on a plain row (CmdFlags::Pausable) has no continuation hook: it would have to leave
    // the plain class for that, and every small read would pay. Instead the ordinary executor names
    // the one operation that may ask (`plain`), a plain run says that all of its members may
    // (`run`), and the handler leaves its request here for the owner to capture after it returns.
    const Op* plain = nullptr;
    bool run = false;
    LongRequest* request = nullptr;
    uint64_t units = 0;  // what the last question was about (collection_yielding)
    uint64_t later = 0;  // about how many bytes of its reply a command has left to its slices
};
inline constinit thread_local LongYieldHook long_yield_hook;
// Only a reply that does not fit into one slice can pause. Up to that size, which the worker has
// learned from this kind of row, the handler answers directly: to pin a version, copy the rows and
// box a function for a pause that never comes cost more than ten small fields themselves.
// The size comes first: a small read loads one worker-local number and is done with the question.
// Everything behind it is out of line, here and in the handlers: with a branch for the long case in it a
// handler grew so much that the compiler no longer inlined the steps of its loop, 8 instructions a row.
[[gnu::cold]] [[gnu::noinline]] inline bool collection_may_yield(const Op& op, slices::Kind kind, uint64_t count) {
    long_yield_hook.units = count;
    const bool may = long_yield_hook.op == &op ? long_yield_hook.work != nullptr
                                               : long_yield_hook.run || long_yield_hook.plain == &op;
    return may && slices::aside.pays(slices::targets[kind], count);
}
inline bool collection_yielding(const Op& op, slices::Kind kind, uint64_t count) {
    if (__builtin_expect(count <= slices::targets[kind].units, true)) return false;
    return collection_may_yield(op, kind, count);
}
// Hand the rest of the command to the owner: it runs in slices, writes the reply and completes the
// command. The handler returns without another word. `units`: how much it is, where it was not asked
// about just before.
[[gnu::cold]] [[gnu::noinline]] inline void yield_work(Op& op, slices::Kind first, LongWork work, uint64_t units = 0) {
    LongRequest request{first, std::move(work), units ? units : long_yield_hook.units};
    if (long_yield_hook.op == &op) return long_yield_hook.work(long_yield_hook.context, op, std::move(request));
    long_yield_hook.request = new LongRequest(std::move(request));
    if (long_yield_hook.run) throw LongRead{};
}
// Physical-owner diagnostics: DEBUG reads only the calling owner's copy.
// No cross-thread reads, atomics, or locked-layout storage.
struct LongYieldDiagnostics {
    uint64_t yielding_entries = 0;
    uint64_t early_submit_rotations = 0, early_submit_entries = 0, early_submit_ns = 0;
    uint64_t rotations = 0, serviced = 0, missed = 0;
    uint64_t calls = 0, ran = 0, empty = 0, frozen = 0, stopped = 0;
    uint64_t retry = 0, deferred = 0, admissions = 0, refused = 0;
    uint64_t pending = 0, pending_max = 0;
    uint64_t gave_way = 0, park_pending = 0, gap_max_ns = 0, gap_max_rotations = 0;
    uint64_t gap_hist[6]{}; // <=1us, <=10us, <=100us, <=1ms, <=10ms, above
    uint64_t gather_ns = 0;        // what is longer counts as long, as it was learned
    uint64_t piece_ns = 0;         // how soon the owner looks up
    uint64_t look_ns = 0;          // the cost of a pass that finds nothing
    uint64_t slice_max_ns = 0;     // the longest slice: here the rule can be seen to hold or not, ...
    uint32_t slice_max_kind = 0;   // ... and what it was (slices::Kind)
    uint32_t owner = 0;
    bool rotation_pending = false, rotation_serviced = false;
};
inline constinit thread_local LongYieldDiagnostics long_yield_diagnostics;
// Called only inside the existing pending-long-work branch, after freeze admission.
// Return entry time so sending short-work consequences remains part of S.
template<class RingType, class Clock>
inline uint64_t submit_before_long(RingType& ring, LongYieldDiagnostics& d, Clock clock) {
#ifndef TOMO_SEND_EARLY_REMOVED
    if (!ring.sq_ready()) return 0; // epoll has no deferred entries
    ++d.early_submit_rotations;
    const uint64_t start = clock();
    const int submitted = ring.submit_and_reap();
    const uint64_t elapsed = clock() - start;
    d.early_submit_ns += elapsed;
    if (submitted > 0) {
        d.early_submit_entries += static_cast<uint64_t>(submitted);
    }
#ifndef TOMO_SEND_EARLY_REV1
    return elapsed;
#else
    return 0; // negative control: revision 1 excluded entry time from S
#endif
#else
    (void)ring; (void)d; (void)clock;
    return 0;
#endif
}

}
