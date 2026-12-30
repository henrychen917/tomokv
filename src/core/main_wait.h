// What the main thread waits for while the workers serve (Server::monitor_controllers): a signal, its next
// sample for INFO, a worker that works again after everybody had rested, and a wall clock that was set.
//
// Expiry, the deadlines of blocked commands and the save schedule are times of the wall clock, and a
// worker sleeps by the monotonic one. As long as nobody sets the wall clock both say the same. The
// kernel reports a set clock on a descriptor. The main thread watches it and wakes all sleeping workers,
// and each reads its times again.
#pragma once
#include "signal_doorbell.h"
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <unistd.h>

namespace tomo {
class MainWait {
public:
    MainWait()
        : bell_(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)),
          clock_(::timerfd_create(CLOCK_REALTIME, TFD_NONBLOCK | TFD_CLOEXEC)) {
        watch_clock();
    }
    ~MainWait() {
        if (bell_ >= 0) ::close(bell_);
        if (clock_ >= 0) ::close(clock_);
    }
    MainWait(const MainWait&) = delete;
    MainWait& operator=(const MainWait&) = delete;

    // A worker, on a beat of its cron. What it has counted comes before this.
    void ring() {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (!rests_.load(std::memory_order_relaxed) || !rests_.exchange(false, std::memory_order_relaxed)) return;
        const uint64_t one = 1;
        while (::write(bell_, &one, sizeof(one)) < 0 && errno == EINTR) {}
    }
    // The main thread has nothing left to sample. It looks once more after this: whoever has counted
    // something that this look does not see finds `rests_`. False: no bell, it keeps its beat.
    bool rest() {
        if (bell_ < 0) return false;
        rests_.store(true, std::memory_order_seq_cst);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        return true;
    }
    void work() { rests_.store(false, std::memory_order_relaxed); }

    static constexpr uint32_t kNoTime = UINT32_MAX;
    // True: the wall clock was set. The signal stays readable, for the workers' rings.
    bool wait(uint32_t timeout_ms) {
        pollfd events[] = {{signal_doorbell_fd(), POLLIN, 0}, {bell_, POLLIN, 0}, {clock_, POLLIN, 0}};
        const int timeout = timeout_ms == kNoTime ? -1 : static_cast<int>(timeout_ms & INT_MAX);
        if (::poll(events, 3, timeout) <= 0) return false;
        uint64_t count;
        if (events[1].revents) (void)!::read(bell_, &count, sizeof(count));
        if (!events[2].revents) return false;
        const bool set = ::read(clock_, &count, sizeof(count)) < 0 && errno == ECANCELED;
        watch_clock();
        return set;
    }

private:
    // A time that never comes, and is cancelled when somebody sets the clock.
    void watch_clock() {
        itimerspec never{};
        never.it_value.tv_sec = INT32_MAX * int64_t{4};
        if (clock_ >= 0 &&
            ::timerfd_settime(clock_, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &never, nullptr) != 0) {
            ::close(clock_);
            clock_ = -1;
        }
    }
    int bell_, clock_;
    alignas(64) std::atomic<bool> rests_{false};  // read on every beat of a worker's cron
};
}  // namespace tomo
