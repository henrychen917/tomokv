// Boot-only receive ring policy. Sidecars exist only for --uring-recv-ring != 0;
// no fields are added to the transport, loop or Client. Issuer-only policy state;
// atomic counters may be sampled by INFO. The two group ids alternate on resize.
#pragma once
#include "recv_multishot.h"
#include <memory>
#include <string>

namespace tomo {
struct RecvRingControl {
    RecvBufferRing alternate;
    bool automatic = false;
    unsigned current = 0;
    int retiring = -1;
    uint64_t requests[2]{};
    uint64_t slices[2]{};
    uint64_t next_check_ns = 0, last_completions = 0, last_enobufs = 0;
    unsigned low_windows = 0;
    std::atomic<uint64_t> size{0}, grows{0}, shrinks{0}, retired{0}, failures{0};

    // Sample every 100 ms. Grow only with >=256 completions and >1% ENOBUFS,
    // AND more clients than buffers. Four low-population windows shrink to 64.
    uint32_t target(uint64_t now, size_t clients, uint64_t completions, uint64_t enobufs) {
        if (!automatic || now < next_check_ns) return 0;
        next_check_ns = now + 100000000;
        const uint64_t done = completions - last_completions;
        const uint64_t empty = enobufs - last_enobufs;
        last_completions = completions;
        last_enobufs = enobufs;
        const auto count = size.load(std::memory_order_relaxed);
        low_windows = clients <= 64 ? low_windows + 1 : 0;
        if (retiring >= 0) return 0;
        if (count > 64 && low_windows >= 4) return 64;
        if (count < 128 && clients > count && done >= 256 && empty > done / 100)
            return static_cast<uint32_t>(count * 2);
        return 0;
    }
    bool can_retire() const {
        return retiring >= 0 && requests[retiring] == 0 && slices[retiring] == 0;
    }
};
inline std::array<std::unique_ptr<RecvRingControl>, 128> recv_ring_controls;
inline std::string recv_ring_report(uint32_t tid, bool json = false) {
    const auto* s = recv_ring_controls[tid].get();
    if (!s) return {};
    char text[512];
    auto v = [](const auto& n) { return static_cast<unsigned long long>(n.load(std::memory_order_relaxed)); };
    if (json)
        std::snprintf(text, sizeof(text), "\"recv_ring\":{\"size\":%llu,\"grows\":%llu,\"shrinks\":%llu,\"retired\":%llu,\"failures\":%llu},",
                      v(s->size), v(s->grows), v(s->shrinks), v(s->retired), v(s->failures));
    else
        std::snprintf(text, sizeof(text), "recv_ring_thread_%u:size=%llu,grows=%llu,shrinks=%llu,retired=%llu,failures=%llu\r\n",
                      tid, v(s->size), v(s->grows), v(s->shrinks), v(s->retired), v(s->failures));
    return text;
}
}  // namespace tomo
