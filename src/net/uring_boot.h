// Cold ring allocation and boot reservation. No command-path state lives here.
#pragma once
#include <liburing.h>
#include <mutex>
#include <vector>

namespace tomo {
extern bool g_ring_boot_fallback;
extern int g_ring_boot_errno;
extern unsigned g_ring_boot_reduced_rings;
extern long g_ring_test_fail;
extern std::mutex g_ring_boot_mutex;

void ring_read_test_hook();
int ring_allocate(unsigned entries, io_uring& ring, bool track, bool disabled,
                  bool& deferred, unsigned* allocated_entries = nullptr);
struct BootNativeRing {
    io_uring ring{};
    unsigned entries = 0;
    int cpu = -1;
    bool track = false;
    bool deferred = true;
};
struct BootRingReservations {
    std::vector<BootNativeRing*> rings;
    void clear();
    ~BootRingReservations();
};
extern BootRingReservations g_boot_rings;
// cpus is the resolved worker CPU array when pinning is enabled, otherwise null.
// Affinity setup/restore failures are fatal boot errors rather than silently
// allocating on an unintended node or leaving the boot thread pinned.
bool ring_reserve_boot(unsigned workers, bool fused, unsigned& failed_worker,
                       const char*& failed_role, const int* cpus = nullptr);
}  // namespace tomo
