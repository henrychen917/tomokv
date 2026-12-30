// Posting for tests that know a producer only by its number.
#pragma once
#include "src/core/thread.h"
#include <map>
#include <memory>
#include <mutex>

namespace tomo {
// Kept for the whole process: a full channel remembers whom to tell about room.
inline ThreadCtx& test_producer(uint32_t id) {
    static std::mutex mutex;
    static std::map<uint32_t, std::unique_ptr<ThreadCtx>> all;
    std::lock_guard lock(mutex);
    auto& one = all[id];
    if (!one) {
        one = std::make_unique<ThreadCtx>();
        one->init(id, Role::Ifid, 1, 0);
        if (!one->init_task_inbox_local_fused()) std::abort();
    }
    return *one;
}
template <Door D>
bool post_from(ThreadCtx& owner, uint32_t from, DoorItem<D> item, Ring& ring, LoopSignals& sig) {
    ThreadCtx& producer = test_producer(from);
    const uint64_t sent = producer.sig().wakes_sent;
    const bool ok = owner.post<D>(producer, ring, item) == Posted::Yes;
    sig.wakes_sent += producer.sig().wakes_sent - sent;
    return ok;
}
}  // namespace tomo
