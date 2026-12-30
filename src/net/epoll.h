// epoll.h — the second network event engine, selected at boot by --net-io epoll.
//
// IoLoop uses this readiness engine when --net-io selects epoll. io_uring remains the default
// with a ring per thread and DEFER_TASKRUN; epoll also supports environments where older or
// hardened kernels, seccomp-blocked containers, or hypervisors prevent io_uring_setup.
//
// The engine controls how an IO thread waits for and consumes network readiness. Routing,
// shard ownership, ROB retirement order and reply structure share the parse -> route -> retire ->
// stage -> write pipeline. IoLoop::run selects a template instantiation at boot; helpers also
// retain engine state for transport-specific operations.
//
// THE THREE SHAPE DIFFERENCES, stated once here because every subtlety below follows from them:
//   1. io_uring COMPLETES operations; epoll only REPORTS READINESS. So under epoll the io thread
//      issues recv/send/accept itself, synchronously, and the "completion" is the syscall's return
//      value fed to the same accounting the CQE result feeds.
//   2. io_uring holds a pointer into our buffers while a recv/send is in flight. epoll never does.
//      Read-buffer relocation still requires ROB quiescence. Output relocation also respects
//      OpenSSL retry reservations. Closing clients still wait for safe_to_release's operation,
//      retire-post and WATCH lifetime fences.
//   3. epoll has no cross-thread doorbell of its own. io_uring has msg_ring. See uring.h for the
//      eventfd mailbox that implements the same executor/channel wake interface.
//
// EDGE TRIGGERED, ARMED ONCE PER OWNERSHIP TENURE, NEVER HOT-PATH RE-ARMED. A connection is added
// when an IO thread acquires ownership and normally remains registered until ::close(). Runtime
// migration uses a reversible registration hand-off: at an event-loop boundary the
// destination pre-registers the fd while the old owner registers a duplicated descriptor for the
// same socket, then removes its original entry before the connection-owner edge. Destination and
// backup events are ignored during preparation. Commit closes the backup; rollback makes that
// already-registered duplicate the Client's fd and closes the original. Thus every ADD/dup is a
// reversible preflight operation, never a post-commit or rollback connection-loss point.
// Edge triggering retains the standard obligation: read/write until EAGAIN, and if we stop early
// (no read space, ROB full) remember that ourselves rather than expecting another edge. Client's
// recv_armed_ carries exactly that memory under this engine -- true means "we reached EAGAIN, an
// edge is owed", false means "there may be more, retry without waiting".
#pragma once
#include <sys/epoll.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <fcntl.h>
#include <algorithm>
#include <atomic>
#include <bit>
#include <climits>
#include <new>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include "transport.h"

namespace tomo {

// Owns an epoll descriptor and its last event batch for one IoLoop. The loop owns batch access;
// migration preparation can add/delete destination registrations from the source IO through
// ThreadCtx hooks. These call kernel epoll_ctl; this wrapper supplies no lock. Separate sets
// preserve SO_REUSEPORT accept distribution. init/add/del return failure. An interrupted
// poll leaves an empty batch. Losing the event set is fatal.
class EpollSet {
public:
    // Included from epoll.h. Keep the c1 inline footprint and IoLoop offsets.
    // kMaxEvents describes the old array extent only, never an epoll_wait limit.
    static constexpr int kMaxEvents = 256;
    class Batch {
        // Reuse one packed event's space for the spill pointer and capacity.
        // EpollSet itself is only four-byte aligned in IoLoop.
        static constexpr unsigned local = kMaxEvents - 1;
        unsigned capacity_ = local;
        epoll_event* spill_ [[gnu::packed]] = nullptr;
        epoll_event events_[local];

    public:
        Batch() = default;
        Batch(const Batch&) = delete;
        Batch& operator=(const Batch&) = delete;
        ~Batch() { delete[] spill_; }
        epoll_event* data() { return spill_ ? spill_ : events_; }
        const epoll_event& operator[](int i) const { return (spill_ ? spill_ : events_)[i]; }

        int prepare(unsigned live) {
            constexpr unsigned limit = INT_MAX / sizeof(epoll_event);
            const auto wanted = std::clamp(live, 1u, limit);
            if (wanted > capacity_ || (spill_ && wanted <= capacity_ / 4)) {
                const auto next = wanted <= local ? local : std::min(limit, std::bit_ceil(wanted));
                auto* fresh = next == local ? nullptr : new (std::nothrow) epoll_event[next];
                // ET edges beyond a short batch stay on the kernel ready
                // list. Keep the last usable batch under allocation pressure.
                if (fresh || next == local) {
                    delete[] spill_;
                    spill_ = fresh;
                    capacity_ = next;
                }
            }
            return std::min(wanted, capacity_);
        }
    };
    static_assert(sizeof(Batch) == kMaxEvents * sizeof(epoll_event));

    EpollSet() = default;
    ~EpollSet() { shutdown(); }
    EpollSet(const EpollSet&) = delete;
    EpollSet& operator=(const EpollSet&) = delete;

    bool init() {
        fd_ = ::epoll_create1(EPOLL_CLOEXEC);
        if (fd_ < 0) {
            std::perror("epoll_create1");
            return false;
        }
        return true;
    }
    void shutdown() {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
        live_.store(0, std::memory_order_relaxed);
    }
    bool add(int target, uint32_t events, uint64_t tag) {
        epoll_event ev{};
        ev.events = events;
        ev.data.u64 = tag;
        if (::epoll_ctl(fd_, EPOLL_CTL_ADD, target, &ev) != 0) return false;
        live_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    // Count only successful registrations, including doorbells, listeners
    // and both reversible migration interests. Only the issuer resizes.
    bool del(int target) {
        if (::epoll_ctl(fd_, EPOLL_CTL_DEL, target, nullptr) != 0) return false;
        live_.fetch_sub(1, std::memory_order_relaxed);
        return true;
    }
    // Blocking (or, with timeout_ms == 0, polling) wait. EINTR is reported as zero events rather
    // than as an error: the loop's next pass re-reads its stop flag, which is how shutdown lands.
    int wait(int timeout_ms) {
        const auto count = events_.prepare(live_.load(std::memory_order_relaxed));
        const int n =
            poll_result("epoll_wait", ::epoll_wait(fd_, events_.data(), count, timeout_ms));
        return n > 0 ? n : 0;
    }
    // Preserve sub-ms grace. ppoll on the epoll descriptor is level
    // triggered, so an older kernel still hands the ET batch to wait(0).
    // UINT64_MAX: only an event ends the wait.
    int wait_ns(uint64_t ns) {
        const timespec interval{static_cast<time_t>(ns / 1000000000),
                                static_cast<long>(ns % 1000000000)};
        const timespec* const timeout = ns == UINT64_MAX ? nullptr : &interval;
        const auto count = events_.prepare(live_.load(std::memory_order_relaxed));
        int n = ::epoll_pwait2(fd_, events_.data(), count, timeout, nullptr);
        if (n < 0 && errno == ENOSYS) {
            pollfd descriptor{fd_, POLLIN, 0};
            n = poll_result("ppoll(epoll)", ::ppoll(&descriptor, 1, timeout, nullptr));
            if (n > 0) {
                if (descriptor.revents & (POLLNVAL | POLLERR | POLLHUP))
                    transport_failure("ppoll(epoll)", descriptor.revents & POLLNVAL ? EBADF : EIO);
                n = poll_result("epoll_wait", ::epoll_wait(fd_, events_.data(), count, 0));
            }
        } else
            n = poll_result("epoll_pwait2", n);
        return n;
    }
    // Re-entrant connection passes borrow a stack batch, preserving an outer wait's events.
    int wait_into(Batch& events) {
        const auto capacity = events.prepare(live_.load(std::memory_order_relaxed));
        const int n = poll_result("epoll_wait", ::epoll_wait(fd_, events.data(), capacity, 0));
        return n > 0 ? n : 0;
    }
    const epoll_event& event(int i) const { return events_[i]; }
    int fd() const { return fd_; }  // cold, issuer-only NAPI registration

private:
    int fd_ = -1;
    std::atomic<unsigned> live_{0};
    Batch events_;
};

// Epoll requires O_NONBLOCK because the IO thread issues recv/send/accept itself; blocking would
// park every connection it owns. TLS socket BIO handshakes also require nonblocking descriptors.
inline bool set_nonblocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    return ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

}  // namespace tomo
