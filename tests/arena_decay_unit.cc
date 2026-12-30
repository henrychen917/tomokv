// Memory that a worker has freed goes back to the system also when nobody asks it for anything
// (audit STORE.19). Two threads, each with an arena of its own, as workers have them. One of them frees
// and then does nothing but what the beat of its cron does; the other one sleeps all the time.
#include <malloc.h>
#include <sys/types.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <thread>
#include <vector>
#include "src/base/alloc.h"

using namespace tomo;
// Read by jemalloc at its start: a tenth of the usual time.
extern "C" const char* malloc_conf;
const char* malloc_conf = "dirty_decay_ms:1000,muzzy_decay_ms:0";

static uint64_t now_ms() {
    return uint64_t(std::chrono::steady_clock::now().time_since_epoch().count()) / 1000000;
}
static unsigned own_arena() {
    unsigned arena = 0;
    size_t size = sizeof(arena);
    if (mallctl("thread.arena", &arena, &size, nullptr, 0)) std::abort();
    return arena;
}
// Pages of an arena that are free and still resident.
static size_t dirty(unsigned arena) {
    size_t size = sizeof(size_t), pages = 0;
    uint64_t epoch = 1;
    mallctl("epoch", nullptr, nullptr, &epoch, sizeof(epoch));
    char name[64];
    std::snprintf(name, sizeof(name), "stats.arenas.%u.pdirty", arena);
    if (mallctl(name, &pages, &size, nullptr, 0)) std::abort();
    return pages;
}

int main() {
    bool ok = true;
    const auto check = [&](bool yes, const char* what) {
        std::printf("%s %s\n", yes ? "PASS" : "FAIL", what);
        ok &= yes;
    };
    constexpr uint64_t kBeat = 20;
    const auto fill = [] {
        std::vector<void*> blocks;
        for (int i = 0; i < 40000; ++i) blocks.push_back(alloc_raw(512));
        return blocks;
    };
    // A worker that has gone to rest. What another one frees of its blocks lies in its arena.
    std::promise<std::vector<void*>> lent;
    std::promise<unsigned> whose;
    std::promise<void> over;
    std::thread asleep([&] {
        bind_thread_arena();
        ArenaDecay decay;
        decay.bind();
        whose.set_value(own_arena());
        lent.set_value(fill());
        over.get_future().wait();
    });
    std::thread worker([&] {
        check(bind_thread_arena(), "an arena of its own");
        ArenaDecay decay;
        decay.bind();
        const unsigned mine = own_arena(), other = whose.get_future().get();
        const auto free_all = [&](std::vector<void*> blocks) {
            for (void* p : blocks) free_sized(p, 512);
        };
        // Its cron beats until nothing is left. Returns how long that was, in ms.
        uint64_t beats = 0, spent = 0;
        const auto idle = [&](uint64_t limit) {
            const uint64_t begin = now_ms();
            for (beats = spent = 0; decay.left() && now_ms() - begin < limit; ++beats) {
                const auto t = std::chrono::steady_clock::now();
                decay.beat(now_ms(), kBeat);
                spent += uint64_t((std::chrono::steady_clock::now() - t).count());
                std::this_thread::sleep_for(std::chrono::milliseconds(kBeat));
            }
            return now_ms() - begin;
        };

        free_all(fill());
        const size_t before = dirty(mine);
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        const size_t kept = dirty(mine);
        std::printf("asleep: %zu pages free and resident, %zu after 1.5 s\n", before, kept);
        check(before > 1000 && kept * 2 >= before, "fixture: nobody looks, and the allocator keeps it");

        const uint64_t took = idle(5000);
        std::printf("on the beat: %zu left after %zu ms, %zu beats, %.2f us each\n", dirty(mine), size_t(took),
                    size_t(beats), spent / 1000.0 / beats);
        check(!dirty(mine), "all of it goes back while the worker is idle");
        check(took < 2000 && !decay.left(), "then the cron can rest");

        void* one = alloc_raw(100);
        idle(5000);
        check(!decay.left(), "a worker that frees nothing keeps no beat");
        free_sized(one, 100);
        check(decay.left(), "one that has freed something does");
        idle(5000);

        free_all(lent.get_future().get());
        const size_t there = dirty(other);
        const uint64_t both = idle(5000);
        std::printf("in the arena of a worker at rest: %zu pages, %zu after %zu ms\n", there, dirty(other), size_t(both));
        check(there > 1000 && !dirty(other), "what it frees of another worker at rest goes back too");
    });
    worker.join();
    over.set_value();
    asleep.join();
    std::puts(ok ? "arena_decay_unit: PASS" : "arena_decay_unit: FAIL");
    return !ok;
}
