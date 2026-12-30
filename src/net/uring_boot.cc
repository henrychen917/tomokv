// Cold allocation and reservation implementation; linked only by ring users.
#include "uring_boot.h"
#include "../base/database_variant.h"
#include "../base/topology.h"
#include "../core/genthread_pipeline.h"
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstdio>
#include <sched.h>
#include <string>

namespace tomo {
std::string ring_boot_info;

bool g_ring_boot_fallback = false;
int g_ring_boot_errno = 0;
unsigned g_ring_boot_reduced_rings = 0;

// Read explicitly once by main before workers. -1 means every native allocation;
// N >= 0 fails the next N queue-init calls (including compatibility/size retries).
long g_ring_test_fail = 0;
void ring_read_test_hook() {
    const char* value = std::getenv("TOMO_TEST_URING_FAIL");
    if (!value) return;
    char* end = nullptr;
    long n = std::strtol(value, &end, 10);
    if (end != value && !*end && n >= -1) g_ring_test_fail = n;
}
std::mutex g_ring_boot_mutex;
int ring_queue_init(unsigned entries, io_uring* ring, io_uring_params* params) {
    // Init only, serialized with reservation claims and later controller ring creation.
    if (g_ring_test_fail != 0) {
        if (g_ring_test_fail > 0) --g_ring_test_fail;
        return -ENOMEM;
    }
    return io_uring_queue_init_params(entries, ring, params);
}

namespace {
// DEFER_TASKRUN and its visibility bit are one capability. Completion
// ownership counts sends and persistence separately, even on a plain ring.
constexpr unsigned tuned = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN |
                           IORING_SETUP_SUBMIT_ALL | IORING_SETUP_TASKRUN_FLAG;

struct Allocation {
    unsigned requested_flags = 0, effective_flags = 0;
    unsigned attempts = 0, allocated = 0, sq = 0, cq = 0;
    int compatibility_error = 0, error = 0;
};

// The index is Ring::bind_entry_counters' physical (worker, issuer) slot.
// Only boot writes these records, under g_ring_boot_mutex. Keep the receipt
// after the disabled mapping moves to its issuer.
struct Reservation {
    BootNativeRing* pending = nullptr;
    Allocation allocation;
    unsigned requested = 0;
    int cpu = -1, allocation_cpu = -1, owner_cpu = -1, fd = -1;
    bool reserved = false, consumed = false, enabled = false;
};
std::vector<Reservation> reservations;

// Boot only. Format each slot exactly once, after enable or after the
// process has selected epoll. INFO never touches a live Ring or its counters.
void append_record(unsigned index, const Reservation& record, const char* fallback) {
    const auto& a = record.allocation;
    const unsigned worker = index / 2;
    const bool owner = index % 2;
    const char* issuer = owner ? "ex" : "io";
    const unsigned flags = a.effective_flags;
    auto format = [&](char* out, size_t size) {
        return std::snprintf(
            out, size,
            "uring_ring_%u_%s:worker=%u,issuer=%s,slot=%u,track=%d,cpu=%d,"
            "allocation_cpu=%d,owner_cpu=%d,fd=%d,requested_entries=%u,allocated_entries=%u,"
            "sq_entries=%u,cq_entries=%u,requested_flags=%u,effective_flags=%u,"
            "taskrun=%d,deferred=%d,attempts=%u,compat_errno=%d,errno=%d,"
            "reserved=%d,consumed=%d,enabled=%d,fallback=%s,sq_cq_bytes=%zu\r\n",
            worker, issuer, worker, issuer, index, owner, record.cpu,
            record.allocation_cpu, record.owner_cpu, record.enabled ? record.fd : -1,
            record.requested, a.allocated, a.sq, a.cq, a.requested_flags, flags,
            !!(flags & IORING_SETUP_TASKRUN_FLAG), !!(flags & IORING_SETUP_DEFER_TASKRUN),
            a.attempts, a.compatibility_error, a.error, record.reserved, record.consumed,
            record.enabled, fallback, record.enabled ?
                a.sq * (sizeof(io_uring_sqe) + sizeof(unsigned)) + a.cq * sizeof(io_uring_cqe) : 0);
    };
    const int length = format(nullptr, 0);
    if (length < 0) std::abort();
    const size_t start = ring_boot_info.size();
    ring_boot_info.resize(start + length);
    if (format(ring_boot_info.data() + start, length + 1) != length) std::abort();
}

int allocate(unsigned entries, io_uring& ring, bool disabled, bool& deferred, Allocation& result) {
    // Each reserved issuer watches shutdown and (in the multi-DB image)
    // the database eventfd. Leave one entry to make independent progress.
    const unsigned floor = disabled ? 1u + 1u + !kSingleDatabase : 1u;
    if (entries < floor) {
        result.error = EINVAL;
        return -EINVAL;
    }
    unsigned flags = tuned;
    const unsigned required = disabled ? IORING_SETUP_R_DISABLED : 0;
    result.requested_flags = flags | required;
    for (;;) {
        io_uring_params params{};
        params.flags = flags | required;
        ++result.attempts;
        int rc = ring_queue_init(entries, &ring, &params);
        if (rc >= 0) {
            // Use the effective setup on this mapping, never a boot-wide probe.
            // Do not transfer a ring that can hide work from the park recheck.
            deferred = ring.flags & IORING_SETUP_DEFER_TASKRUN;
            if ((ring.features & IORING_FEAT_NODROP) && ring.sq.ring_entries >= floor &&
                ring.cq.ring_entries >= floor &&
                (!deferred || (ring.flags & IORING_SETUP_TASKRUN_FLAG)) &&
                (ring.flags & required) == required) {
                result.effective_flags = ring.flags;
                result.allocated = entries;
                result.sq = ring.sq.ring_entries;
                result.cq = ring.cq.ring_entries;
                return 0;
            }
            io_uring_queue_exit(&ring);
            ring = {};
            rc = -EOPNOTSUPP;
        }
        // Memory pressure gets smaller rings first, retaining tuned flags. The
        // final request can be non-power-of-two. Keep actual kernel sizes.
#ifndef TOMO_URING_NEGATIVE_CONTROL
        if (rc == -ENOMEM && entries > floor) {
            entries = std::max(floor, entries / 2);
            continue;
        }
#endif
        // Preserve the old-kernel retry, including R_DISABLED for reservations:
        // an enabled ring would bind SINGLE_ISSUER to the boot thread.
        if (flags) {
            result.compatibility_error = -rc;
            flags = 0;
            continue;
        }
        result.error = -rc;
        return rc;
    }
}
}  // namespace

void ring_explicit_epoll(unsigned workers) {
    ring_boot_info.clear();
    for (unsigned i = 0; i < 2 * workers; ++i) append_record(i, {}, "explicit");
}

int ring_allocate(unsigned entries, io_uring& ring, bool /*track*/, bool disabled,
                  bool& deferred, unsigned* allocated_entries) {
    Allocation result;
    const int rc = allocate(entries, ring, disabled, deferred, result);
    if (rc == 0 && allocated_entries) *allocated_entries = result.allocated;
    return rc;
}

void BootRingReservations::clear() {
    for (auto* slot : rings) {
        io_uring_queue_exit(&slot->ring);
        delete slot;
    }
    rings.clear();
    if (this == &g_boot_rings)
        for (auto& record : reservations) record.pending = nullptr;
}
BootRingReservations::~BootRingReservations() { clear(); }
BootRingReservations g_boot_rings;

// Called by Ring::init under the boot lock. Recheck the reservation identity
// even for equal requests, unpinned workers and a shared CPU.
int ring_claim_boot(unsigned index, unsigned entries, bool track,
                    std::vector<BootNativeRing*>::iterator first, io_uring& ring, bool& deferred) {
    auto& slots = g_boot_rings.rings;
    auto* slot = index < reservations.size() ? reservations[index].pending : nullptr;
    const auto it = std::find(first, slots.end(), slot);
    if (!slot || it == slots.end() || slot->entries != entries || slot->track != track ||
        (slot->cpu >= 0 && slot->cpu != sched_getcpu())) {
        // Never replace a miss with an opportunistic third ring. Other workers
        // will also fail closed while the boot gate joins any previous issuers.
        g_boot_rings.clear();
        // A cancelled peer may reach the worker barrier before the failing
        // issuer. Propagate the original cause through that arrival too.
        return g_ring_boot_errno ? -g_ring_boot_errno : -ENOENT;
    }
    auto& record = reservations[index];
    record.owner_cpu = sched_getcpu();
    record.pending = nullptr;
    record.consumed = true;
    // liburing owns the mappings. Moving the descriptor transfers their
    // lifetime, and R_DISABLED binds SINGLE_ISSUER here on the worker.
    ring = slot->ring;
    deferred = slot->deferred;
    slots.erase(it);
    delete slot;
    const int rc = io_uring_enable_rings(&ring);
    if (rc < 0) {
        io_uring_queue_exit(&ring);
        g_ring_boot_errno = record.allocation.error = -rc;
        g_boot_rings.clear();
    } else {
        record.enabled = true;
        if (slots.empty()) {
            for (unsigned i = 0; i < reservations.size(); ++i) {
                const auto& item = reservations[i];
                append_record(i, item, item.allocation.compatibility_error ? "plain" : "none");
            }
        }
    }
    return rc;
}

bool ring_reserve_boot(unsigned workers, unsigned& failed_worker,
                       const char*& failed_role, const int* cpus, uint32_t maxclients) {
    std::lock_guard<std::mutex> lock(g_ring_boot_mutex);
    if (!g_boot_rings.rings.empty()) std::abort();
    g_ring_boot_errno = 0;
    g_ring_boot_fallback = false;
    g_ring_boot_reduced_rings = 0;
    ring_boot_info.clear();
    const auto requested = worker_ring_entries(workers, maxclients);
    g_boot_rings.owner_entries = owner_ring_entries(workers);
    g_boot_rings.io_entries = requested;
    if (!requested) {
        failed_worker = 0;
        failed_role = "EX";
        g_ring_boot_errno = EINVAL;
        g_ring_boot_fallback = true;
        return false;
    }
    reservations.assign(2 * workers, {});
    g_boot_rings.rings.reserve(reservations.size());
    hw::CpuMask original;
    auto affinity_error = [&](unsigned tid, const char* phase, int error) {
        g_boot_rings.clear();
        g_ring_boot_fallback = false;
        g_ring_boot_errno = error;
        failed_worker = tid;
        failed_role = phase;
        return false;
    };
    auto restore = [&] {
        return !cpus || ::sched_setaffinity(0, original.size(), original.data()) == 0;
    };
    if (cpus && !original.read()) return affinity_error(0, "affinity query", errno);
    for (unsigned tid = 0; tid < workers; ++tid) {
        if (cpus) {
            if (int rc = original.pin(cpus[tid])) {
                if (!restore()) return affinity_error(tid, "affinity restore", errno);
                return affinity_error(tid, "affinity pin", rc);
            }
        }
        // The owner request comes first, then IO, even for equal sizes.
        bool owner = true;
// The disabled mappings live until the matching issuer consumes each one.
        for (unsigned entries : {g_boot_rings.owner_entries, g_boot_rings.io_entries}) {
            auto* slot = new BootNativeRing;
            slot->entries = entries;
            slot->cpu = cpus ? cpus[tid] : -1;
            slot->track = owner;
            auto& record = reservations[2 * tid + owner];
            record.requested = entries;
            record.cpu = slot->cpu;
            record.allocation_cpu = sched_getcpu();
// The disabled mappings live until the matching issuer consumes each one.
            slot->issuer = 2 * tid + owner;
            unsigned actual = entries;
            const int rc = allocate(entries, slot->ring, true, slot->deferred, record.allocation);
            actual = record.allocation.allocated;
            if (rc < 0) {
                delete slot;
#ifndef TOMO_URING_KEEP_RESERVATIONS_CONTROL
                g_boot_rings.clear();
#endif
                for (unsigned i = 0; i < reservations.size(); ++i)
                    append_record(i, reservations[i], "epoll");
                g_ring_boot_fallback = true;
                g_ring_boot_errno = -rc;
                failed_worker = tid;
                failed_role = owner ? "EX" : "IO";
                if (!restore()) return affinity_error(tid, "affinity restore", errno);
                return false;
            }
            if (actual < entries) ++g_ring_boot_reduced_rings;
            record.pending = slot;
            record.reserved = true;
            record.fd = slot->ring.ring_fd;
            g_boot_rings.rings.push_back(slot);
            owner = false;
        }
    }
    if (!restore()) return affinity_error(0, "affinity restore", errno);
    return true;
}
}  // namespace tomo
