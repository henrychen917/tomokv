// The table of descriptors, which all threads of the process share.
//
// When a new descriptor does not fit, the kernel doubles the table. If the process has more than one
// thread, the one that asks then waits until no CPU can still be reading the old table (Linux:
// expand_fdtable, synchronize_rcu). In a server without other work that took 8 to 57 ms, inside an accept
// or while a small file was opened, and no other thread can end it. A worker serves nobody in that time.
// A process with one thread does not wait. So the server takes the whole table before its first worker
// starts, and if somebody allows more clients later, a thread waits that has nothing else to do.
#pragma once
#include "../persist/syncer.h"
#include "hw_facts.h"
#include "round.h"
#include <algorithm>
#include <climits>
#include <cstdint>
#include <fcntl.h>
#include <sys/eventfd.h>
#include <unistd.h>

// Only the server has read the boot facts.
namespace tomokv_hw { const Facts& facts() __attribute__((weak)); }

namespace tomo {

// Room for `count` descriptors: one is put at the end and closed, and the table keeps its size. It costs a
// pointer for each. A limit of a billion clients is not worth more memory than any fixed cost may take
// (rounds::share). What does not fit, or what the kernel refuses, grows when it is needed, as before.
inline int descriptor_table_reserve(uint64_t count) {
    const uint64_t memory = tomokv_hw::facts ? tomokv_hw::facts().memory_ceiling.value_or(UINT64_MAX) : UINT64_MAX;
    count = std::min({count, memory / rounds::share / sizeof(void*), uint64_t{INT_MAX}});
    const int any = count ? ::eventfd(0, EFD_CLOEXEC) : -1;
    if (any < 0) return -1;
    const int last = ::fcntl(any, F_DUPFD_CLOEXEC, static_cast<int>(count - 1));
    if (last >= 0) ::close(last);
    ::close(any);
    return last;
}

// The same while the workers run.
inline void descriptor_table_grow(uint64_t count) {
    const auto grow = [](void* argument) {
        return descriptor_table_reserve(reinterpret_cast<uintptr_t>(argument));
    };
    (void)storage::Syncer::call(storage::Syncer::Lane::Create, grow, reinterpret_cast<void*>(count));
}

}  // namespace tomo
