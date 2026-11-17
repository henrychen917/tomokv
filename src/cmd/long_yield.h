// Owner-only BITCOUNT continuation hook. Only the study executor installs it;
// child Ops in scripts/transactions do not match the public ROB slot.
#pragma once
#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>
namespace tomo {
class Op;
class Shard;
struct ScanYieldState {
    uint64_t cursor = 0;
    uint64_t key_limit = 0;
    uint64_t progress[2]{}; // Owner-private cumulative home and slot budgets.
    uint32_t remaining = 0, limit = 0;
    std::string match, type;
    std::vector<std::string> keys;
};
// Owner-only; no table pointer survives a sub-step. Returns true at a boundary.
bool long_yield_scan_step(Shard&, Op&, ScanYieldState&);
void long_yield_scan_reply(Op&, const ScanYieldState&);
struct LongYieldHook {
    Op* op = nullptr;
    Op* scan_op = nullptr;
    uint32_t scan_limit = 0;
    void (*scan_start)(void*, Shard&, Op&, ScanYieldState&&) = nullptr;
    void* context = nullptr;
    void (*start)(void*, Shard&, Op&, const char*, uint32_t, int64_t, int64_t, bool, bool) = nullptr;
};
inline constinit thread_local LongYieldHook long_yield_hook;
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
