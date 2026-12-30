// Boot-only rendezvous shared by main.cc, genthread.cc and the generated
// fused boot in reorder.cc. Main advances Loaded -> Ready -> Running; main or, in
// split boot, a failing worker may call stop(). Workers report their own slots.
//
// The gate's public phase is monotonic: Loaded -> Ready -> Running (or Stopping).  Per-worker
// state makes every arrival and gave-up edge once-only, so a stop racing either rendezvous cannot
// leave main waiting for a counter that the worker will never increment.
#pragma once

#include <atomic>
#include "signal_doorbell.h"
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

namespace tomo {

// Owns the mutex-protected phase, first failure and per-worker arrival states;
// it owns no threads. Construct before launch and keep alive until all join.
// Main calls wait_loaded/advance_ready/wait_ready/advance_running; each worker
// calls arrive/wait/give_up for one valid slot. stop() may wake either side.
// Mutex unlock/lock publishes initialization and phase changes. Relaxed stop
// loads cancel boot. Main multiplexes phase arrivals and the signal doorbell,
// then releases workers through stop(). Worker calls abort on bad ids or
// out-of-order states; main's advances return false when phase, arrival count or
// failure state forbids them. give_up accepts any state for a valid id. Reported
// failure or stopping makes the corresponding waits return false.
class FusedBootGate {
public:
    enum class Phase : uint8_t { Loaded, Ready, Running, Stopping };

    explicit FusedBootGate(uint32_t workers)
        : workers_(workers), worker_state_(workers, WorkerState::Loading) {
        if (arrivals_ < 0) fail_locked("cannot open boot eventfd");
    }
    ~FusedBootGate() {
        if (arrivals_ >= 0) ::close(arrivals_);
    }

    bool arrive_loaded(uint32_t tid, bool ok, const std::string& error) {
        std::lock_guard<std::mutex> lock(mu_);
        check_tid(tid);
        if (worker_state_[tid] != WorkerState::Loading) std::abort();
        loaded_++;
        if (ok && phase_ != Phase::Stopping) {
            worker_state_[tid] = WorkerState::Loaded;
        } else {
            mark_gave_up_locked(tid);
            if (!ok) fail_locked(error.empty() ? "unified thread initialization failed" : error);
        }
        notify_locked();
        return worker_state_[tid] == WorkerState::Loaded;
    }

    bool wait_until_ready(uint32_t tid, const std::atomic<bool>& stop) {
        std::unique_lock<std::mutex> lock(mu_);
        check_tid(tid);
        if (worker_state_[tid] != WorkerState::Loaded) std::abort();
        if (!wait_for_phase_locked(lock, Phase::Ready, stop)) {
            mark_gave_up_locked(tid);
            notify_locked();
            return false;
        }
        return true;
    }

    bool arrive_ready(uint32_t tid) {
        std::lock_guard<std::mutex> lock(mu_);
        check_tid(tid);
        if (worker_state_[tid] != WorkerState::Loaded) std::abort();
        // A worker can leave wait_until_ready(), spend time arming its listeners, and return after
        // main has observed a signal and moved the gate to Stopping. That is an ordinary stop edge,
        // not an impossible transition.
        if (phase_ == Phase::Stopping) {
            mark_gave_up_locked(tid);
            notify_locked();
            return false;
        }
        if (phase_ != Phase::Ready) std::abort();
        worker_state_[tid] = WorkerState::Ready;
        ready_++;
        notify_locked();
        return true;
    }

    bool wait_until_running(uint32_t tid, const std::atomic<bool>& stop) {
        std::unique_lock<std::mutex> lock(mu_);
        check_tid(tid);
        if (worker_state_[tid] != WorkerState::Ready) std::abort();
        if (!wait_for_phase_locked(lock, Phase::Running, stop)) {
            mark_gave_up_locked(tid);
            notify_locked();
            return false;
        }
        worker_state_[tid] = WorkerState::Running;
        return true;
    }

    void give_up(uint32_t tid, const std::string& error) {
        std::lock_guard<std::mutex> lock(mu_);
        check_tid(tid);
        mark_gave_up_locked(tid);
        fail_locked(error);
        notify_locked();
    }

    bool wait_loaded(const std::atomic<bool>& stop) {
        std::unique_lock<std::mutex> lock(mu_);
        wait_main_locked(lock, [&] { return loaded_ == workers_; }, stop);
        return loaded_ == workers_ && !failed_ && phase_ != Phase::Stopping &&
               !stop.load(std::memory_order_relaxed);
    }

    bool advance_ready(const std::atomic<bool>& stop) {
        std::lock_guard<std::mutex> lock(mu_);
        if (stop.load(std::memory_order_relaxed)) {
            phase_ = Phase::Stopping;
            notify_locked();
            return false;
        }
        if (phase_ != Phase::Loaded || loaded_ != workers_ || failed_) return false;
        phase_ = Phase::Ready;
        notify_locked();
        return true;
    }

    bool wait_ready(const std::atomic<bool>& stop) {
        std::unique_lock<std::mutex> lock(mu_);
        wait_main_locked(lock, [&] { return ready_ + gave_up_ == workers_; }, stop);
        return ready_ == workers_ && !failed_ && phase_ == Phase::Ready &&
               !stop.load(std::memory_order_relaxed);
    }

    bool advance_running(const std::atomic<bool>& stop) {
        std::lock_guard<std::mutex> lock(mu_);
        if (stop.load(std::memory_order_relaxed)) {
            phase_ = Phase::Stopping;
            notify_locked();
            return false;
        }
        if (phase_ != Phase::Ready || ready_ != workers_ || failed_) return false;
        phase_ = Phase::Running;
        notify_locked();
        return true;
    }

    void stop() {
        std::lock_guard<std::mutex> lock(mu_);
        phase_ = Phase::Stopping;
        notify_locked();
    }

    uint32_t gave_up() const {
        std::lock_guard<std::mutex> lock(mu_);
        return gave_up_;
    }

    std::string error() const {
        std::lock_guard<std::mutex> lock(mu_);
        return error_;
    }

private:
    enum class WorkerState : uint8_t { Loading, Loaded, Ready, Running, GaveUp };

    const int arrivals_ = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);

    void notify_locked() {
        cv_.notify_all();
        if (arrivals_ < 0) return;
        const uint64_t one = 1;
        ssize_t n;
        do n = ::write(arrivals_, &one, sizeof(one));
        while (n < 0 && errno == EINTR);
        if (n != sizeof(one) && !(n < 0 && errno == EAGAIN)) std::abort();
    }

    void check_tid(uint32_t tid) const {
        if (tid >= workers_) std::abort();
    }

    void mark_gave_up_locked(uint32_t tid) {
        if (worker_state_[tid] == WorkerState::GaveUp || worker_state_[tid] == WorkerState::Running)
            return;
        worker_state_[tid] = WorkerState::GaveUp;
        gave_up_++;
    }

    void fail_locked(const std::string& error) {
        failed_ = true;
        if (error_.empty()) error_ = error.empty() ? "unified boot failed" : error;
    }

    bool wait_for_phase_locked(std::unique_lock<std::mutex>& lock, Phase target,
                               const std::atomic<bool>& stop) {
        while (phase_ != Phase::Stopping &&
               static_cast<uint8_t>(phase_) < static_cast<uint8_t>(target) &&
               !stop.load(std::memory_order_relaxed)) {
            cv_.wait(lock);
        }
        return phase_ != Phase::Stopping && !stop.load(std::memory_order_relaxed) &&
               static_cast<uint8_t>(phase_) >= static_cast<uint8_t>(target);
    }

    template <typename Predicate>
    void wait_main_locked(std::unique_lock<std::mutex>& lock, Predicate done,
                          const std::atomic<bool>& stop) {
        while (!done() && !failed_ && phase_ != Phase::Stopping &&
               !stop.load(std::memory_order_relaxed)) {
            pollfd waits[] = {{arrivals_, POLLIN, 0}, {signal_doorbell_fd(), POLLIN, 0}};
            lock.unlock();
            int n;
            do n = ::poll(waits, 2, -1);
            while (n < 0 && errno == EINTR);
            if (n > 0 && (waits[0].revents & POLLIN)) {
                uint64_t count;
                while (::read(arrivals_, &count, sizeof(count)) < 0 && errno == EINTR) {
                }
            }
            lock.lock();
            if (n < 0 || waits[1].revents) {
                if (n < 0) fail_locked("boot poll failed");
                phase_ = Phase::Stopping;
                notify_locked();
            }
        }
    }

    const uint32_t workers_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::vector<WorkerState> worker_state_;
    Phase phase_ = Phase::Loaded;
    uint32_t loaded_ = 0;
    uint32_t ready_ = 0;
    uint32_t gave_up_ = 0;
    bool failed_ = false;
    std::string error_;
};

}  // namespace tomo
