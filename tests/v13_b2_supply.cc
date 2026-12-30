// Observe both vector capacities before destruction. No real registration.
#include "src/net/recv_ring_control.h"
#include <cassert>
#include <dirent.h>

static bool tracing;
static unsigned reject, allocated, released, maps, unmaps, registrations;
static void* vectors[2];
extern "C" void* __real__Znwm(size_t);
extern "C" void* __wrap__Znwm(size_t n) {
    if (!tracing) return __real__Znwm(n);
    if (allocated == reject) throw std::bad_alloc();
    assert(allocated < std::size(vectors));
    return vectors[allocated++] = __real__Znwm(n);
}
extern "C" void __real__ZdlPvm(void*, size_t);
extern "C" void __wrap__ZdlPvm(void* ptr, size_t n) {
    if (tracing)
        for (unsigned i = 0; i < allocated; ++i) released += ptr == vectors[i];
    __real__ZdlPvm(ptr, n);
}
extern "C" void* __real_mmap(void*, size_t, int, int, int, off_t);
extern "C" void* __wrap_mmap(void* addr, size_t bytes, int prot, int flags, int fd, off_t off) {
    auto* p = __real_mmap(addr, bytes, prot, flags, fd, off);
    if (tracing && p != MAP_FAILED) ++maps;
    return p;
}
extern "C" int __real_munmap(void*, size_t);
extern "C" int __wrap_munmap(void* ptr, size_t n) {
    if (tracing) ++unmaps;
    return __real_munmap(ptr, n);
}
extern "C" int __wrap_io_uring_register_buf_ring(io_uring*, io_uring_buf_reg*, unsigned) noexcept {
    ++registrations;
    return -ENOMEM;
}
unsigned descriptors() {
    DIR* d = opendir("/proc/self/fd");
    assert(d);
    unsigned n = 0;
    while (readdir(d)) ++n;
    closedir(d);
    return n;
}
int main() {
    int failures = 0;
    for (reject = 0; reject <= 2; ++reject) {
        tomo::RecvBufferRing pool;
        const unsigned fds = descriptors();
        allocated = released = maps = unmaps = registrations = 0;
        tracing = true;
        int rc = pool.setup(nullptr, 64, ::getpagesize());
        tracing = false;
        const bool ok = rc == -ENOMEM && !pool.active() && maps == 2 && unmaps == maps &&
                        allocated == reject && released == allocated && fds == descriptors() &&
                        registrations == (reject == 2);
        std::printf("%s M.M25 reserves=%u frees=%u maps=%u unmaps=%u registrations=%u\n",
                    ok ? "PASS" : "FAIL", allocated, released, maps, unmaps, registrations);
        failures += !ok;
    }
    return failures != 0;
}
