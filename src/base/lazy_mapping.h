// Cold Linux demand-zero storage. No MAP_POPULATE/NORESERVE: normal kernel commit policy.
#pragma once
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <type_traits>
#include <sys/mman.h>
#include <unistd.h>

namespace tomo {
inline size_t mapping_page_size() { return static_cast<size_t>(::sysconf(_SC_PAGESIZE)); }
inline size_t mapping_bytes(size_t bytes) {
    const size_t page = mapping_page_size();
    return (bytes + page - 1) / page * page;
}
// Cold allocation diagnostic only; never accessed on the command path.
inline std::atomic<unsigned> lazy_mapping_advice_refused{0};
inline void* lazy_mapping(size_t bytes) {
    void* p = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return nullptr;
    // Small first writes must never allocate a THP for an otherwise unused mesh.
    if (::madvise(p, bytes, MADV_NOHUGEPAGE) != 0) {
#ifndef TOMO_FIXPACK_ADVICE_CONTROL
        if (errno == EINVAL || errno == ENOSYS) {
            if (lazy_mapping_advice_refused.exchange(1, std::memory_order_relaxed) == 0)
                std::fprintf(stderr, "WARNING: MADV_NOHUGEPAGE unavailable; mappings retained; "
                             "transparent huge pages may increase first-touch resident memory "
                             "and defeat small-page mesh laziness\n");
            return p;
        }
#endif
        ::munmap(p, bytes);
        return nullptr;
    }
    return p;
}
// A cold snapshot of resident pages, not an all-time high water or allocator accounting.
// mincore neither faults in the payload nor reads concurrent queue contents.
inline size_t mapping_resident_bytes(const void* p, size_t bytes) {
    if (!p || !bytes) return 0;
    const size_t page = mapping_page_size();
    unsigned char resident[256];
    size_t total = 0;
    for (size_t offset = 0; offset < bytes;) {
        const size_t chunk = std::min(bytes - offset, sizeof(resident) * page);
        if (::mincore(static_cast<char*>(const_cast<void*>(p)) + offset, chunk, resident) != 0)
            return total;
        for (size_t i = 0; i < (chunk + page - 1) / page; ++i)
            if (resident[i] & 1) total += page;
        offset += chunk;
    }
    return total;
}
// Pointer-sized owner, preserving ThreadCtx layout. A private header page records teardown
// bounds; default initialization constructs only metadata when T contains unused slot storage.
template <class T> struct LazyArrayDelete {
    void operator()(T* p) const {
        if (!p) return;
        auto* base = reinterpret_cast<size_t*>(reinterpret_cast<char*>(p) - mapping_page_size());
        const size_t count = base[0], bytes = base[1];
        std::destroy_n(p, count);
        ::munmap(base, bytes);
    }
};
template <class T> using LazyArray = std::unique_ptr<T[], LazyArrayDelete<T>>;
template <class T> LazyArray<T> make_lazy_array(size_t count) {
    static_assert(std::is_nothrow_default_constructible_v<T>);
    static_assert(std::is_trivially_destructible_v<T>);
    const size_t page = mapping_page_size();
    const size_t bytes = page + mapping_bytes(count * sizeof(T));
    auto* base = static_cast<size_t*>(lazy_mapping(bytes));
    if (!base) throw std::bad_alloc();
    base[0] = count;
    base[1] = bytes;
    auto* p = reinterpret_cast<T*>(reinterpret_cast<char*>(base) + page);
    ::new (static_cast<void*>(p)) T[count];
    return LazyArray<T>(p);
}
} // namespace tomo
