// The owner reads a lane as its drain does: how much there is (depth), then the entries up to that depth where
// they lie (peek), then it takes them. The load of the depth has to be paired with the producer's
// publication. On x86 a test sees no difference, so this one is for the thread sanitizer: it reports a race
// between the producer's write of an entry and the owner's look at it if the pair is missing.
#include "src/exec/masked_queue.h"
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

struct Entry { uint64_t id, inverse, twice, half; };  // as large as a task

int main() {
    constexpr uint64_t N = 200000;
    auto lanes = std::make_unique<tomo::MaskedSpscArray<Entry, 128>>();
    if (!lanes->init_local_fused(2, 1024)) return 2;
    std::thread producer([&] {
        for (uint64_t i = 0; i < N; ++i)
            while (!lanes->push(1, {i, ~i, 2*i, i/2})) std::this_thread::yield();
    });
    uint64_t seen = 0, wrong = 0;
    while (seen < N) {
        const uint32_t n = lanes->depth(1);
        for (uint32_t i = 0; i < n; ++i) {
            const auto& e = lanes->peek(1, i);
            wrong += e.id != seen+i || e.inverse != ~e.id || e.twice != 2*e.id || e.half != e.id/2;
        }
        for (uint32_t i = 0; i < n; ++i) {
            Entry e;
            if (!lanes->pop_unretired(1, e) || e.id != seen+i) ++wrong;
        }
        lanes->retire_n(1, n);
        seen += n;
        if (!n) std::this_thread::yield();
    }
    producer.join();
    std::printf("%s owner reads a published prefix in place, %llu entries, %llu wrong\n", wrong ? "FAIL" : "ok",
                (unsigned long long)seen, (unsigned long long)wrong);
    return wrong != 0;
}
