// The IO owner's byte allowance for a single socket send. No state follows
// a connection to another worker. See docs/design/network-io.md.
#pragma once
#include "../core/slice_target.h"
#include "conn.h"

namespace tomo {
class SendTurn {
    slices::Target target_;
    uint32_t page_ = 0;
    uint32_t gather_ = 0;
    uint32_t samples_ = 0;
    uint64_t cheap_ = 0;
    const Client* sample_ = nullptr;
    uint64_t start_ = 0;
    uint32_t offered_ = 0;

public:
    // With no serving FIFO (joined shutdown), drain up to the kernel limit.
    uint32_t bytes = send_limits().bytes;

    void start(uint64_t page) {
        const auto limit = send_limits().bytes;
        page_ = page && page <= limit && std::has_single_bit(page) ? uint32_t(page) : 1;
        gather_ = std::min<uint64_t>(limit, uint64_t(page_) * rounds::width);
        bytes = target_.units = gather_;
    }

    // Once per sample period, price an ordinary send of one kernel page
    // using the first page of real work. No clock reads on ordinary replies.
    // Keep the first observation until its completion. Otherwise two
    // streams can keep replacing each other's samples on every CQE.
    // Queue time counts on uring. A slow page cannot raise the allowance.
    uint32_t begin(const Client& client, uint64_t now) {
        if (sample_) return bytes;
        sample_ = &client;
        start_ = now;
        offered_ = samples_ ? bytes : page_;
        return offered_;
    }
    [[gnu::noinline]] uint32_t begin(const Client& client) {
        return sample_ ? bytes : begin(client, slices::clock_ns());
    }
    void forget(const Client& client) {
        if (sample_ == &client) sample_ = nullptr;
    }
    void finish(const Client& client, uint32_t accepted, uint64_t now) {
        if (sample_ != &client) return;
        sample_ = nullptr;
        if (accepted != offered_ || now <= start_) return;
        const uint64_t elapsed = now - start_;
        if (!samples_) {
            if (!cheap_ || elapsed < cheap_) cheap_ = elapsed;
        } else {
            target_.observe(accepted, elapsed, slices::tick,
                            rounds::multiply<uint64_t>(rounds::width, cheap_));
            // Preserve one gather of ordinary replies, even after a peer
            // stalls. The next full send can then teach us a higher rate.
            bytes = target_.units = std::clamp(target_.units, gather_, send_limits().bytes);
        }
        if (++samples_ == rounds::samples) samples_ = 0;
    }
    [[gnu::noinline]] void finish(const Client& client, uint32_t accepted) {
        if (sample_ == &client) finish(client, accepted, slices::clock_ns());
    }
};
} // namespace tomo
