// Serverless allocation inventory; reports native ring denial without retry or fallback.
#include "src/core/io_loop.h"
#include <cstdio>
#include <thread>
#include <jemalloc/jemalloc.h>
using namespace tomo;
static size_t stat(const char* key) {
    size_t value = 0, size = sizeof(value);
    mallctl(key, &value, &size, nullptr, 0);
    return value;
}
int main() {
#define SIZE(T) std::printf(#T "=%zu\n", sizeof(T))
    SIZE(IoLoop); SIZE(FusedExLoop); SIZE(ExLoop); SIZE(TaskInbox); SIZE(ThreadCtx);
    SIZE(Shard); SIZE(Client); SIZE(Ring); SIZE(ReadyMask); SIZE(LoopSignals);
#undef SIZE
    std::thread worker([] {
        unsigned arena = 0;
        size_t size = sizeof(arena);
        mallctl("thread.arena", &arena, &size, nullptr, 0);
        uint64_t epoch = 1;
        size = sizeof(epoch);
        mallctl("epoch", &epoch, &size, &epoch, sizeof(epoch));
        char key[100];
        for (const char* name : {"base", "internal", "resident", "mapped"}) {
            std::snprintf(key, sizeof(key), "stats.arenas.%u.%s", arena, name);
            std::printf("worker arena %u %s=%zu\n", arena, name, stat(key));
        }
    });
    worker.join();
    io_uring ring{};
    io_uring_params params{};
    params.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN |
                   IORING_SETUP_SUBMIT_ALL | IORING_SETUP_R_DISABLED;
    const int rc = io_uring_queue_init_params(4096, &ring, &params);
    std::printf("native IO allocation rc=%d sq=%zu cq=%zu sqes=%u\n", rc,
                ring.sq.ring_sz, ring.cq.ring_sz, ring.sq.sqes_sz);
    if (!rc) io_uring_queue_exit(&ring);
}
