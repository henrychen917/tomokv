// One producer's view of physical lane demand. Floors only affect fresh
// admission. Neither queued work nor an in-call reservation consults them.
struct TaskDemand {
    uint16_t count[kMaxThreads]{};
    bool empty() const {
        uint16_t any = 0;
        for (auto n : count) any |= n;
        return !any;
    }
    void set(uint32_t tid, uint32_t n) {
        if (n > UINT16_MAX || tid >= kMaxThreads) std::abort();
        count[tid] = static_cast<uint16_t>(n);
    }
    void assign(const uint32_t* needed, uint32_t workers) {
        for (uint32_t t = 0; t < workers; ++t) set(t, needed[t]);
    }
};

class ThreadCtx;
struct TaskInbox : MaskedChannelArray<Task, kMaxThreads> {
    struct Interest {
        std::atomic<ThreadCtx*> source{nullptr};
        std::atomic<uint32_t> wanted{0};
        // The other channels of the same producer that refused it, one bit per Door. No count is
        // needed: a visit empties such a channel.
        std::atomic<uint32_t> lanes{0};
    };
    // Stable worker pointers only. No pointer into a waiter, ROB or connection
    // crosses the physical lane. Cancellation and a late edge can race safely.
    Interest interests[kMaxThreads];
    ThreadCtx* consumer = nullptr;
    alignas(kCacheLine) std::atomic<bool> changed{false};
    alignas(kCacheLine) TaskDemand holder, demotion, fresh, refused;
    TaskDemand retry;
    bool retry_blocked = false;
    bool move_credit = false;
    uint32_t stale_target = UINT32_MAX;
    uint32_t floor(uint32_t to) const {
        // A physical slot accumulated for one holder can satisfy any holder.
        return std::max<uint32_t>({holder.count[to], demotion.count[to], retry.count[to],
                                   uint32_t(to == stale_target)}) +
               uint32_t(fresh.count[to]);
    }
    ScatterState* waves = nullptr;
    ScatterState* last_wave = nullptr;

    void released(const rounds::Shares& shares);
};
