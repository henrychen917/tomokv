// Owner diagnostics and cold, physical-worker deadline subscriptions.
// A worker without work sleeps at once. It stays awake only for commands that wait here for a step
// of another worker, and no longer than a wake-up would cost them (AwakeSpell in step_wait.h).
#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

namespace tomo {
struct alignas(64) IdleStats {
    std::atomic<uint64_t> parks{0}, empty_passes{0}, spin_passes{0}, shortened{0};
    std::atomic<uint64_t> wake_ns{0};  // what a wake-up takes, from the bell to the first look
    // Both must read zero: work that waited for a timer because nobody rang (docs/design/sleep-and-wakeup.md).
    std::atomic<uint64_t> wakes_missing{0};     // a door was up and no message came for it
    std::atomic<uint64_t> work_unannounced{0};  // no door was up, yet the next pass found work
    std::atomic<uint64_t> timer_returns{0};
    std::atomic<bool> descriptor_return{false};
    static void note(std::atomic<uint64_t>& counter) {
        counter.store(counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }

    // The check behind the two counts. It starts when a sleep ends by its timer, so a busy worker
    // only tests `audit`. While it runs the worker stays marked as parked: a producer still between
    // its door and its message then sends that message, and is not taken for a silent one.
    enum Audit : uint8_t {
        Off,
        Watch,  // nothing was up and no timer is due: the next pass should find nothing
        Door,   // a door was up: its message may still be in the producer's ring
        Work    // the pass found work: the same
    };
    std::atomic<uint8_t> audit{Off};  // written by the owner, read by the checks of its peers
    // In the wait itself, so every message of its own has left. Parked says less: strict order still
    // has some to send after that (Server::ord_prepare_park).
    std::atomic<bool> waits{false};
    uint8_t settling = 0;             // passes since every producer has sent
    bool rung = false;                // a door was up already, so its message must come
    // Lines of waiting workers that this one has entered for a sleep. It leaves them when the pass
    // ends, and while the check runs it stays in them, for the reason above (IoLoop::idle_audit_end).
    bool step_line = false, slow_line = false;
    uint32_t sent = 0;                // own messages whose acknowledgements those passes can see
    // Work of this pass that nobody waits for and nobody announces: the cron, and freeing old
    // versions and detached tables once the last reader has moved on.
    uint32_t upkeep = 0;
    uint64_t timer_due = 0;           // the next real timer, without the beat of the cron
    uint64_t arrivals = 0, messages = 0;
    std::vector<uint64_t> peer_passes;  // of each worker that was awake; kPassed: it has sent all
    static constexpr uint64_t kPassed = UINT64_MAX;
    Audit audit_state() const { return Audit(audit.load(std::memory_order_relaxed)); }
};

// Each producer owns a monotone generation sequence and publishes the
// earliest time for its source. A replacement takes a fresh generation.
// Context is worker-lived. Callbacks run on that worker outside the lock,
// and can schedule the next generation. Take wins over concurrent cancel.
class IdleDeadlines {
public:
    enum Source : unsigned { Seal, Pull, ShortVisit, Count };
    using Service = void (*)(void*, uint64_t);
    uint64_t next() const { return next_.load(std::memory_order_seq_cst); }

    template<class Wake>
    bool arm(Source source, uint64_t generation, uint64_t ns, Service service,
             void* context, Wake wake) {
        if (!service || ns == UINT64_MAX) return false;
        bool earlier;
        {
            std::lock_guard lock(mutex_);
            auto& slot = slots_[source];
            if (generation <= slot.generation) return false;
            earlier = ns < next();
            slot = {generation, ns, service, context};
            publish();
        }
        if (earlier) wake();
        return true;
    }
    bool cancel(Source source, uint64_t generation) {
        std::lock_guard lock(mutex_);
        auto& slot = slots_[source];
        if (generation != slot.generation || !slot.service) return false;
        slot = {generation};
        publish();
        return true;
    }
    unsigned service(uint64_t ns) {
        if (next() > ns) return 0;
        unsigned did = 0;
        for (auto& slot : slots_) {
            Slot due;
            {
                std::lock_guard lock(mutex_);
                if (slot.ns > ns || !slot.service) continue;
                due = slot;
                slot = {slot.generation};
                publish();
            }
            due.service(due.context, due.generation);
            ++did;
        }
        return did;
    }

private:
    struct Slot {
        uint64_t generation = 0, ns = UINT64_MAX;
        Service service = nullptr;
        void* context = nullptr;
    };
    void publish() {
        uint64_t minimum = UINT64_MAX;
        for (const auto& slot : slots_) if (slot.ns < minimum) minimum = slot.ns;
        next_.store(minimum, std::memory_order_seq_cst);
    }
    std::atomic<uint64_t> next_{UINT64_MAX};
    std::mutex mutex_;
    Slot slots_[Count];
};
}  // namespace tomo
