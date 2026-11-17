// Deterministic liburing boundary simulation: no server or kernel io_uring needed.
#include "src/net/uring.h"
#include <dirent.h>
#include <fcntl.h>
#include <cassert>
#include <vector>
#include <string>

static std::vector<unsigned> attempts;
static int fail_errno = 0;
static int live = 0;
static unsigned fail_from = 0;
static int enables = 0;
static int expected_cpu = -1;
extern "C" int __wrap_io_uring_queue_init_params(unsigned entries, io_uring* ring,
                                                  io_uring_params* params) {
    if (expected_cpu >= 0) {
        cpu_set_t current;
        assert(sched_getaffinity(0, sizeof(current), &current) == 0);
        assert(CPU_COUNT(&current) == 1 && CPU_ISSET(expected_cpu, &current));
    }
    attempts.push_back(entries);
    if (fail_from && attempts.size() >= fail_from) return -EPERM;
    if (fail_errno) return -fail_errno;
    ring->ring_fd = eventfd(0, EFD_CLOEXEC);
    assert(ring->ring_fd >= 0);
    ring->flags = params->flags;
    ++live;
    return 0;
}
extern "C" void __wrap_io_uring_queue_exit(io_uring* ring) {
    assert(live > 0);
    assert(close(ring->ring_fd) == 0);
    --live;
}
extern "C" int __wrap_io_uring_enable_rings(io_uring* ring) {
    assert(ring->flags & IORING_SETUP_R_DISABLED);
    ++enables;
    return 0;
}
static unsigned fds() {
    DIR* dir = opendir("/proc/self/fd");
    assert(dir);
    unsigned n = 0;
    while (readdir(dir)) ++n;
    closedir(dir);
    return n;
}
int main() {
    using namespace tomo;
    unsigned before = fds();
    setenv("TOMO_TEST_URING_FAIL", "-1", 1);
    ring_read_test_hook();
    { Ring ring; assert(!ring.init(4096)); }
    assert(live == 0 && fds() == before);
    // Injected calls bypass liburing; a real ENOMEM checks the exact retry sizes.
    g_ring_test_fail = 0;
    fail_errno = ENOMEM;
    { Ring ring; assert(!ring.init(4096)); }
    assert((attempts == std::vector<unsigned>{4096,2048,1024,512,256,128,64,64}));
    assert(fds() == before);
    fail_errno = 0;
    attempts.clear();
    setenv("TOMO_TEST_URING_FAIL", "1", 1);
    ring_read_test_hook();
    { Ring ring; assert(ring.init(4096)); assert(live == 1);
      assert((attempts == std::vector<unsigned>{2048})); }
    assert(live == 0 && fds() == before);
    g_ring_test_fail = 0;
    unsigned worker = 99; const char* role = nullptr;
    assert(ring_reserve_boot(2, false, worker, role));
    assert(live == 4);
    { Ring ex; Ring io;
      assert(ex.init(1024)); assert(io.init(4096)); assert(enables == 2); }
    assert(live == 2);
    { Ring ex; Ring io; assert(ex.init(1024)); assert(io.init(4096)); }
    assert(live == 0);
    attempts.clear(); fail_from = 3;
    // Failure after earlier reservations must close those reservations too.
    assert(!ring_reserve_boot(2, false, worker, role));
    assert(worker == 1 && std::string(role) == "EX");
    assert(g_ring_boot_fallback && g_ring_boot_errno == EPERM);
    assert(live == 0 && fds() == before && g_boot_rings.rings.empty());
    // Non-memory errors get compatibility retry, never pointless size retries.
    fail_from = 0;
    attempts.clear(); fail_errno = ENOSYS;
    { Ring ring; assert(!ring.init(1024)); }
    assert((attempts == std::vector<unsigned>{1024,1024}));
    fail_errno = 0;
    g_ring_test_fail = 1;
    assert(ring_reserve_boot(1, true, worker, role));
    assert(g_ring_boot_reduced_rings == 1);
    { Ring ex; Ring io; ex.track_owned_completions();
      assert(ex.init(1024)); assert(io.init(4096)); }
    assert(g_boot_rings.rings.empty() && live == 0);
    // Reserve on a resolved worker CPU, then verify restoration on success
    // and allocation failure. Existing claim tests above cover unpinned mode.
    cpu_set_t original, restored, target;
    assert(sched_getaffinity(0, sizeof(original), &original) == 0);
    int cpu = 0;
    while (!CPU_ISSET(cpu, &original)) ++cpu;
    expected_cpu = cpu;
    assert(ring_reserve_boot(1, false, worker, role, &cpu));
    assert(sched_getaffinity(0, sizeof(restored), &restored) == 0);
    assert(CPU_EQUAL(&original, &restored));
    CPU_ZERO(&target);
    CPU_SET(cpu, &target);
    assert(sched_setaffinity(0, sizeof(target), &target) == 0);
    { Ring ex; Ring io; assert(ex.init(1024)); assert(io.init(4096)); }
    assert(g_boot_rings.rings.empty() && live == 0);
    assert(sched_setaffinity(0, sizeof(original), &original) == 0);
    fail_errno = EPERM;
    assert(!ring_reserve_boot(1, false, worker, role, &cpu));
    assert(sched_getaffinity(0, sizeof(restored), &restored) == 0);
    assert(CPU_EQUAL(&original, &restored));
    assert(g_boot_rings.rings.empty() && live == 0 && fds() == before);
    expected_cpu = -1;
    fail_errno = 0;
    if (CPU_COUNT(&original) > 1) {
        int other = cpu + 1;
        while (!CPU_ISSET(other, &original)) ++other;
        const int cpus[] = {cpu, other};
        assert(ring_reserve_boot(2, false, worker, role, cpus));
        // Start the second worker first: it must leave the first CPU's
        // reservations intact, rather than taking the first size match.
        CPU_ZERO(&target);
        CPU_SET(other, &target);
        assert(sched_setaffinity(0, sizeof(target), &target) == 0);
        { Ring ex; Ring io; assert(ex.init(1024)); assert(io.init(4096)); }
        assert(g_boot_rings.rings.size() == 2);
        for (const auto* slot : g_boot_rings.rings) assert(slot->cpu == cpu);
        CPU_ZERO(&target);
        CPU_SET(cpu, &target);
        assert(sched_setaffinity(0, sizeof(target), &target) == 0);
        { Ring ex; Ring io; assert(ex.init(1024)); assert(io.init(4096)); }
        assert(g_boot_rings.rings.empty() && live == 0);
        assert(sched_setaffinity(0, sizeof(original), &original) == 0);
    }
    g_ring_epoll_mode = true;
    { Ring ring; assert(ring.init(4096)); assert(fds() == before + 1); }
    assert(fds() == before);
    std::puts("uringfallback unit: PASS");
}
