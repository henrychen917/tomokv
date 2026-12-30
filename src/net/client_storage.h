// Allocation charges for privately owned connection state. A container's
// inline header is part of its enclosing allocation. Count backing stores,
// including unused capacity, independently of the number of live elements.
#pragma once
#include "../base/alloc.h"
#include <list>
#include <memory>
#include <malloc.h>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace tomo::client_storage {
inline size_t heap(const void* p) {
    return p ? ::malloc_usable_size(const_cast<void*>(p)) : 0;
}

// For allocations whose base is hidden by the C++ runtime (aligned arrays,
// make_shared and container nodes), use the checked jemalloc size classes.
// Sanitizer images have the same requested sizes without jemalloc rounding.
inline size_t allocation(size_t request) {
#if defined(TOMO_JEMALLOC)
    return good_size(request);
#else
    return request;
#endif
}
template <typename T>
inline size_t array(size_t n) {
    // The Linux C++ ABI prefixes a non-trivially destructible array with an
    // element count padded to element alignment. data() is not the malloc base.
    constexpr size_t cookie = std::is_trivially_destructible_v<T>
        ? 0 : std::max(alignof(T), sizeof(size_t));
    return n ? allocation(n * sizeof(T) + cookie) : 0;
}
template <class T>
inline size_t shared_object() {
    using Block = std::_Sp_counted_ptr_inplace<T, std::allocator<void>, __gnu_cxx::_S_atomic>;
    return allocation(sizeof(Block));
}
// The sizes of what the runtime allocates follow from the request. Asking the allocator costs a
// lookup in its own tables each time.
inline size_t heap(const std::string& s) {
    return s.capacity() > std::string{}.capacity() ? allocation(s.capacity() + 1) : 0;
}
template <typename T>
inline size_t heap(const std::vector<T>& items) {
    return items.capacity() ? allocation(items.capacity() * sizeof(T)) : 0;
}
template <typename T>
inline size_t object(const T* p) {
    return p ? allocation(sizeof(T)) : 0;
}
template <class HashTable>
inline size_t node(const HashTable&) {
    // libstdc++ caches the hash in some node types (in particular strings).
    using Node = std::__detail::_Hash_node<typename HashTable::value_type,
        std::__cache_default<typename HashTable::key_type, typename HashTable::hasher>::value>;
    return allocation(sizeof(Node));
}
template <class HashTable>
inline size_t table(const HashTable& t) {
    // The empty single-bucket sentinel lives in the header.
    return node(t) * t.size() +
        (t.bucket_count() > 1 ? allocation(t.bucket_count() * sizeof(void*)) : 0);
}
template <typename T>
inline size_t heap(const std::list<T>& items) {
    return items.size() * allocation(sizeof(std::_List_node<T>));
}
template <typename T>
inline size_t heap(const std::set<T>& items) {
    return items.size() * allocation(sizeof(std::_Rb_tree_node<T>));
}

// The deferred queue owns both deque blocks and a reallocated block map.
// Its map node never moves. Rebinding the allocator keeps one IO-only debit.
template <typename T>
struct QueueAllocator {
    using value_type = T;
    size_t* bytes;
    explicit QueueAllocator(size_t& n) noexcept : bytes(&n) {}
    template <typename U>
    QueueAllocator(const QueueAllocator<U>& from) noexcept : bytes(from.bytes) {}
    T* allocate(size_t n) {
        auto* p = std::allocator<T>{}.allocate(n);
        *bytes += heap(p);
        return p;
    }
    void deallocate(T* p, size_t n) noexcept {
        *bytes -= heap(p);
        std::allocator<T>{}.deallocate(p, n);
    }
    bool operator==(const QueueAllocator&) const = default;
};
} // namespace tomo::client_storage
