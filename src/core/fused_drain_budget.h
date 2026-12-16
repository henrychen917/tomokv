// Time bound for ordinary fused inbox drains, including the mask-independent idle audit.
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include "config.h"
#include "genthread_pipeline.h"

namespace tomo {

struct alignas(64) FusedDrainBudget {
    // Physical owner only. A deadline can split a scan across several IO turns.
    // Fresh scans always start at producer zero with the ordinary executor batch.
    uint32_t next_producer = 0;
    uint32_t batch_cap = kGenthreadExBatchOps;
    // One writer, concurrent INFO readers. Publish each changed total once per call.
    std::atomic<uint64_t> hits{0}, max_us{0}, batches{0}, capped_batches{0};

    // recv(p, i) gathers the next task from p into slot i. Retire after gathering
    // each task, executing a full batch before its last retire. Only the final
    // partial batch runs after the last retire.
    template <class Mask, class Inbox, class Receive, class Execute, class Clock>
    uint32_t drain(Mask& notify, Inbox& inbox, uint32_t producers, bool unmasked,
                   Receive&& recv, Execute&& exec, Clock&& clock) {
        const uint64_t start = clock();
        constexpr uint64_t limit = uint64_t{kFusedDrainBudgetUs} * 1000;
        const uint32_t first = next_producer;
        uint32_t w = first >> 6;
        uint64_t pending[Mask::kWords]{};
        uint64_t any = 0;
        if (unmasked) {
            // The idle audit clears all hints before probing even quiet lanes.
            for (uint32_t word = 0; word < Mask::kWords; ++word) {
                (void)notify.take(word);
                if (word * 64 >= producers) continue;
                const uint32_t count = std::min(64u, producers - word * 64);
                pending[word] = UINT64_MAX >> (64 - count);
                any |= pending[word];
            }
        } else {
            // Match drain_tasks: publications to later words during execution
            // belong to this scan. Take those words only when we reach them.
            pending[w] = notify.take(w);
            any = pending[w];
        }

        // Charge setup to the deadline, then share one monotonic sample between
        // successive batches. Empty lanes and individual receives never read it.
        uint64_t last = clock();
        const bool setup_expired = producers && last - start >= limit;
        bool hit = any && setup_expired;
        uint32_t cap = batch_cap;
        uint32_t taken = 0, held = 0, ran = 0, capped = 0;
        auto finish_batch = [&](uint32_t n) {
            const uint64_t now = clock();
            const uint64_t elapsed = now - last;
            last = now;
            taken += n;
            ++ran;
            capped += cap < kGenthreadExBatchOps;
            // Learn from full batches even when they hit the deadline. A
            // short tail ends this scan, so its cap is never carried forward.
            const uint64_t threshold = n * kLongYieldQuantumNs;
            if (elapsed > threshold) cap = 1;
            else if (elapsed < threshold && cap < kGenthreadExBatchOps)
                cap = std::min(2 * cap, kGenthreadExBatchOps);
            return now - start >= limit;
        };

        // Walk set bits starting at the cursor. On wrap, the first word has
        // only its low prefix left. Keep a batch open across producer changes.
        uint32_t last_served = first;
        uint64_t bits = pending[w] & (UINT64_MAX << (first & 63));
        for (uint32_t pass = 0; pass <= Mask::kWords && !hit; ++pass) {
            while (bits) {
                const uint32_t p = w * 64 + __builtin_ctzll(bits);
                if (p < producers) {
                    const uint32_t before = taken + held;
                    while (recv(p, held)) {
                        if (++held < cap) {
                            inbox.retire(p);
                            continue;
                        }
                        exec(held);
                        inbox.retire(p);
                        hit = finish_batch(held);
                        held = 0;
                        if (hit) break;
                    }
                    if (taken + held != before) last_served = p;
                    if (hit) break;  // Preserve the active lane and all unvisited bits.
                }
                pending[w] &= ~(uint64_t{1} << (p & 63));
                bits &= bits - 1;
            }
            if (hit) break;
            w = (w + 1) % Mask::kWords;
            if (!unmasked && pass + 1 < Mask::kWords) {
                pending[w] = notify.take(w);
                any |= pending[w];
                hit = any && setup_expired;
            }
            bits = pending[w];
        }
        if (held) {
            exec(held);
            hit = finish_batch(held);
        }
        if (ran) {
            batches.store(batches.load(std::memory_order_relaxed) + ran, std::memory_order_relaxed);
            if (capped)
                capped_batches.store(capped_batches.load(std::memory_order_relaxed) + capped,
                                     std::memory_order_relaxed);
        }
        // A partial tail runs *after* the scan. Even if that one batch takes
        // the entire budget, arrivals during it belong to a new scan. Carrying
        // the cursor or cap over would reorder and split unrelated work.
        if (first || batch_cap != kGenthreadExBatchOps) {
            next_producer = 0;
            batch_cap = kGenthreadExBatchOps;
        }
        if (hit) {
            // A producer already visited may have refilled without a new notification.
            bool remaining = false;
            for (uint32_t p = 0; p < producers; ++p) {
                if (!inbox.depth(p)) continue;
                pending[p >> 6] |= uint64_t{1} << (p & 63);
                remaining = true;
            }
            // OR preserves publications racing the captured mask, including earlier words.
            for (uint32_t word = 0; word < Mask::kWords; ++word)
                if (pending[word]) notify.restore(word, pending[word]);
            hits.store(hits.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
            if (!held && remaining) {
                // Rotate only an interrupted scan, including setup expiry and
                // a full batch that wrapped exactly to the starting producer.
                next_producer = (last_served + 1) % producers;
                if (next_producer == first) next_producer = (first + 1) % producers;
                batch_cap = cap;
            }
        }
        // Include exit repair and trailing empty probes. A short final batch
        // already sampled the end of the scan. No task can be preempted.
        if (hit || (any && !held)) last = clock();
        const uint64_t elapsed_us = (last - start + 999) / 1000;
        if (elapsed_us > max_us.load(std::memory_order_relaxed))
            max_us.store(elapsed_us, std::memory_order_relaxed);
        return taken;
    }
};
static_assert(sizeof(FusedDrainBudget) == 64);

}  // namespace tomo
