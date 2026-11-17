// Cold allocation and reservation implementation; linked only by ring users.
#include "uring_boot.h"
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstdio>
#include <sched.h>

namespace tomo {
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

int ring_allocate(unsigned entries, io_uring& ring, bool track, bool disabled,
                         bool& deferred, unsigned* allocated_entries) {
    [[maybe_unused]] const unsigned floor = std::min(entries, 64u);
    unsigned flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN |
                     IORING_SETUP_SUBMIT_ALL;
    if (track) flags |= IORING_SETUP_TASKRUN_FLAG;
    const unsigned required = disabled ? IORING_SETUP_R_DISABLED : 0;
    for (;;) {
        io_uring_params params{};
        params.flags = flags | required;
        int rc = ring_queue_init(entries, &ring, &params);
        if (rc >= 0) {
            if (allocated_entries) *allocated_entries = entries;
            deferred = flags != 0;
            return 0;
        }
        // Memory pressure gets smaller rings first, retaining tuned flags. The
        // floor leaves room for permanent polls and a useful IO batch; tiny
        // controller rings retain their original requested size.
#ifndef TOMO_URING_NEGATIVE_CONTROL
        if (rc == -ENOMEM && entries > floor) {
            entries = std::max(floor, entries / 2);
            continue;
        }
#endif
        // Preserve the old-kernel retry, including R_DISABLED for reservations:
        // an enabled ring would bind SINGLE_ISSUER to the boot thread.
        if (flags) {
            flags = 0;
            continue;
        }
        return rc;
    }
}

void BootRingReservations::clear() {
    for (auto* slot : rings) {
        io_uring_queue_exit(&slot->ring);
        delete slot;
    }
    rings.clear();
}
BootRingReservations::~BootRingReservations() { clear(); }
BootRingReservations g_boot_rings;

bool ring_reserve_boot(unsigned workers, bool fused, unsigned& failed_worker,
                              const char*& failed_role, const int* cpus) {
    std::lock_guard<std::mutex> lock(g_ring_boot_mutex);
    g_boot_rings.rings.reserve(g_boot_rings.rings.size() + 2 * workers);
    cpu_set_t original;
    if (cpus && sched_getaffinity(0, sizeof(original), &original) != 0) {
        std::perror("ring reservation affinity query");
        std::abort();
    }
    for (unsigned tid = 0; tid < workers; ++tid) {
        if (cpus) {
            cpu_set_t target;
            CPU_ZERO(&target);
            CPU_SET(cpus[tid], &target);
            if (sched_setaffinity(0, sizeof(target), &target) != 0) {
                std::perror("ring reservation affinity set");
                std::abort();
            }
        }
        for (unsigned entries : {1024u, 4096u}) {
            auto* slot = new BootNativeRing;
            slot->entries = entries;
            slot->cpu = cpus ? cpus[tid] : -1;
            slot->track = fused && entries == 1024;
            unsigned actual = entries;
            int rc = ring_allocate(entries, slot->ring, slot->track, true, slot->deferred, &actual);
            if (rc < 0) {
                delete slot;
#ifndef TOMO_URING_KEEP_RESERVATIONS_CONTROL
                g_boot_rings.clear();
#endif
                g_ring_boot_fallback = true;
                g_ring_boot_errno = -rc;
                failed_worker = tid;
                failed_role = entries == 1024 ? "EX" : "IO";
                if (cpus && sched_setaffinity(0, sizeof(original), &original) != 0) {
                    std::perror("ring reservation affinity restore");
                    std::abort();
                }
                return false;
            }
            if (actual < entries) ++g_ring_boot_reduced_rings;
            g_boot_rings.rings.push_back(slot);
        }
    }
    if (cpus && sched_setaffinity(0, sizeof(original), &original) != 0) {
        std::perror("ring reservation affinity restore");
        std::abort();
    }
    return true;
}
}  // namespace tomo
