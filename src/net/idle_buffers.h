// The owner trims input at an idle audit or on its cold cron. A direct
// kernel receive and application pins independently fence relocation.
// Output also excludes sends in flight and OpenSSL plaintext reservations.
#pragma once
#include "conn.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <unordered_map>
#if defined(TOMO_JEMALLOC)
#include <jemalloc/jemalloc.h>
#elif defined(__GLIBC__)
#include <malloc.h>
#endif

namespace tomo {

// Per-IoLoop peak samples keyed by client id; the connection owner calls visit/forget.
// Sampling and shrinking are local. Allocation of a new peak entry can throw; failed buffer
// reallocations retain their old allocations. The pages of what is freed here go back to the system
// like all others (ArenaDecay, base/alloc.h).
class IdleBuffers {
    // Redis 7.4 clientsCronResizeQueryBuffer / clientsCronResizeOutputBuffer:
    // 4 KiB spare, >2 seconds idle, 32 KiB active-query threshold, half-capacity
    // peak comparison, and a five-second output-peak window. Our two 512-byte
    // inline output buffers together provide Redis's 1 KiB minimum.
    struct Peak {
        size_t output_cap[2]{}, output[2]{};
        uint64_t output_reset_ms = 0;
        uint32_t interaction = 0;
    };
    std::unordered_map<uint64_t, Peak> peaks_;

public:
    void forget(uint64_t id) { peaks_.erase(id); }
    // A visit to a client that has been silent for so long leaves nothing for a later one: what still
    // stands is pinned, and the end of that pin is a completion.
    static bool silent(const Client& c, uint32_t now_s) {
        return now_s - c.last_interaction_s() > 2;
    }

    // Every page that is free, in all arenas and at once: when memory is short. Whoever works has to fetch
    // its pages again, so nothing else does this.
    [[gnu::noinline, gnu::cold]] static void purge() {
#if defined(TOMO_JEMALLOC)
        char name[64];
        std::snprintf(name, sizeof(name), "arena.%u.purge", MALLCTL_ARENAS_ALL);
        (void)mallctl(name, nullptr, nullptr, nullptr, 0);
#elif defined(__GLIBC__)
        (void)malloc_trim(0);
#endif
    }
    // The same on a beat of the client timer, once for all workers.
    [[gnu::noinline, gnu::cold]] static void purge_on_beat(uint64_t now_ms, uint64_t period_ms) {
        // Coalesce like output_limit::beat, at the rate that refreshes the memory reading.
        static std::atomic<uint64_t> next_ms{0};
        uint64_t due = next_ms.load(std::memory_order_relaxed);
        if (now_ms >= due &&
            next_ms.compare_exchange_strong(due, now_ms + period_ms, std::memory_order_relaxed))
            purge();
    }

    // A raw single-shot request has to return before the block can
    // shrink. An older application pin does not postpone credit reset.
    bool trim_input(Client& c, bool read_pinned) {
        c.release_receive_blocks();
        if (c.rcap() <= kRbufInitial || c.has_input() || c.msr_held()) return false;
        if (c.rcap_->pinned) return false;
        c.rcap_->trim = true;
        if (read_pinned) return true;
        if (c.resize_input(kRbufInitial)) c.rcap_->trim = false;
        return false;
    }

    // Sample peaks and shrink unused allocations on the connection owner's cron pass. The caller
    // supplies receive/OpenSSL pins; ROB quiescence additionally fences worker argv/direct replies.
    // Return true to request cancellation of a pinned receive, leaving its allocation in place.
    // A failed realloc preserves storage; peak-map insertion can throw. No cross-thread publication
    // occurs here. Capacity growth and cursors capture peaks without per-receive/reply peak stores.
    [[gnu::noinline, gnu::cold]] bool visit(Client& c, uint64_t now_ms, bool read_pinned,
                                            bool output_pinned, uint64_t watermark = 0) {
        if (c.closing() || c.dead() || c.output_failed()) {
            forget(c.id());
            return false;
        }
        const uint32_t now_s = now_ms / 1000;
        const bool idle = silent(c, now_s);
        // What it would use again at once if it went on: the lists and heaps of its replies, the storage of its
        // EXECs. One thousand clients with 64 replies of 1,500 bytes and one EXEC kept 217 KB each.
        if (idle && !output_pinned && !c.send_inflight_ && c.rob_.quiesced()) {
            c.segments_.release_empty_metadata();
            if (c.rob_.release_reply_heaps()) ++reply_retention_releases;
            multi_release_idle(c.multi_session());
            // No dispatched command and no frame waiting to be parsed with a cut of an earlier pass.
            if (auto* writes = c.rob_.open_writes(); writes && !c.has_input())
                writes->release_idle(watermark);
        }
        const bool cancel_read = idle && trim_input(c, read_pinned);
        if (c.buf_[0].cap() == kWbufInline && c.buf_[1].cap() == kWbufInline) {
            forget(c.id());
            return cancel_read;
        }
        Peak& p = peaks_[c.id()];
        const bool new_activity = p.interaction != c.last_interaction_s();
        p.interaction = c.last_interaction_s();
        if (!p.output_reset_ms) p.output_reset_ms = now_ms;
        for (unsigned i = 0; i < 2; ++i) {
            auto& b = c.buf_[i];
            const bool send = i != c.fill_;
            const size_t used = send ? (c.write_drained() ? 0 : b.size() - c.wsent_) : b.size();
            if (b.cap() > p.output_cap[i]) p.output[i] = b.cap();
            if (new_activity) p.output[i] = std::max(p.output[i], b.size());
            p.output_cap[i] = b.cap();
            // A worker can have a direct pointer into fill storage; a kernel send or OpenSSL
            // retry can pin send storage. All must be absent, independently of recv ownership.
            if (!output_pinned && !c.send_inflight_ && c.rob_.quiesced() && used == 0 &&
                b.cap() > kWbufInline && (idle || b.cap() / 2 > p.output[i])) {
                const size_t retain = idle ? kWbufInline : std::max(kWbufInline, p.output[i] + 1);
                if (retain == kWbufInline)
                    b.shrink_to_inline();
                else {
                    char* resized = static_cast<char*>(output_limit::allocate(retain));
                    if (!resized) continue;
                    b.release_heap();  // used == 0
                    b.data_ = resized;
                    b.cap_ = retain;
                    b.len_ = 0;
                }
                ++reply_retention_releases;
                if (send) c.wsent_ = 0;  // reset the fully sent buffer's offset after shrinking
                p.output_cap[i] = b.cap();
            }
            if (now_ms - p.output_reset_ms >= 5000) p.output[i] = used;
        }
        if (now_ms - p.output_reset_ms >= 5000) p.output_reset_ms = now_ms;
        return cancel_read;
    }
};
}  // namespace tomo
