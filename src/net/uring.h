// Per-worker io_uring submission/completion engine and epoll-mode eventfd mailbox. IoLoop,
// ExLoop and persistence code use Ring; each native ring has one submission issuer. Under epoll
// Ring creates no io_uring instance and supplies tagged cross-thread notifications instead.
//
// msg_to/for_each_cqe preserve the wake interface used by Channel::wake, ThreadCtx::wake_if_parked
// and the snapshot epoch barrier. The epoll implementation queues the tag under mail_mu_ before
// ringing eventfd, then presents it as a CQE to the receiving loop's on_cqe switch.
//
// THE TAG MUST SURVIVE, not just the wake. The snapshot epoch barrier posts UrKind::SnapshotStart
// carrying a SnapshotManager*, and the executor that receives it calls begin_snapshot() on that
// pointer. A doorbell that only said "wake up" would silently break BGSAVE under epoll -- the
// executors would never enter the barrier and the snapshot would hang. Hence a mailbox of tags, not
// a bare eventfd counter.
//
// Cost when NOT selected: one predicted-not-taken test on wake_fd_ per outer-loop step (submit,
// wait, drain) and per park-wake. Nothing per operation, nothing per event.
//
// Per-thread rings avoid a shared submission lock and completion bottleneck. SINGLE_ISSUER
// declares one submitting task; DEFER_TASKRUN defers task work until an event-requesting enter.
// Controllers must distinguish loop activity from measured thread CPU time (CPUTIME); deferred
// completion work prevents loop iteration counts from describing the cost of a completed request.
//
// Completion tags preserve 57 address bits. The store's packed pointers have a separate
// range. Never clear high pointer bits or submit an ambiguous tag to either engine.
#pragma once
#include <liburing.h>
#include <poll.h>
#include <sched.h>
#include <algorithm>
#include <sys/eventfd.h>
#include <unistd.h>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#include "uring_boot.h"
#include "transport.h"
#include "../core/signal_doorbell.h"
#include "../core/exec1s.h"
#include "../base/park_net.h"
#ifdef TOMO_PARK_NET_MS
#include "park_sample.h"
#endif

namespace tomo {

// BOOT-LATCHED, WRITTEN ONCE, before any thread that reads it exists (main.cc, before the pool is
// spawned). Not a knob that can be flipped: every Ring in the process must agree, because a uring
// ring cannot receive an eventfd doorbell and an eventfd doorbell cannot receive a msg_ring.
inline bool g_ring_epoll_mode = false;

enum class UrKind : uint8_t {
    Accept = 1,
    Recv = 2,
    Send = 3,
    Close = 4,
    Wake = 5,  // cross-ring notification via msg_ring
    UnixAccept = 6,
    SnapshotStart = 7,  // epoch barrier request; pointer is SnapshotManager
    Shutdown = 8,       // process signal doorbell; no pointer payload
    TlsAccept = 9,
    TlsRecv = 10,
    TlsSend = 11,
    AofIo = 12,       // persistence-engine request; pointer is writer-private request state
    SnapshotIo = 13,  // persistence-engine request; pointer is writer-private request state
    TlsReadPoll = 14,
    TlsWritePoll = 15,
    MigrateCancel = 16,  // source-ring cancellation request; original Recv CQE is the fence
    DatabaseWake = 17,   // physical-worker database grace/boundary eventfd
    WakeSent = 20,       // issuer-side completion, distinct from a peer notification
    // Multishot recv into the IO ring's provided buffers (plain TCP receive); pointer is
    // Client, live until the completion without IORING_CQE_F_MORE (recv_multishot.inc).
    RecvMulti = 21,
};

inline constexpr unsigned kUrAddressBits = 57;
inline constexpr uint64_t kUrAddressMask = (uint64_t{1} << kUrAddressBits) - 1;
static_assert(static_cast<uint64_t>(UrKind::RecvMulti) <= (UINT64_MAX >> kUrAddressBits));

inline uint64_t ur_tag(UrKind k, void* p) {
    const auto address = reinterpret_cast<uintptr_t>(p);
    // All submission sites require a valid tag, including null-payload notifications.
    // The assigned ranges exclude zero and the gap before WakeSent.
    if (address > kUrAddressMask || !((k >= UrKind::Accept && k <= UrKind::DatabaseWake) ||
                                      (k >= UrKind::WakeSent && k <= UrKind::RecvMulti)))
        [[unlikely]]
        std::abort();
    return (static_cast<uint64_t>(k) << kUrAddressBits) | address;
}
inline UrKind ur_kind(uint64_t tag) { return static_cast<UrKind>(tag >> kUrAddressBits); }
template <typename T>
inline T* ur_ptr(uint64_t tag) {
    return reinterpret_cast<T*>(tag & kUrAddressMask);
}

// Owns the native ring or eventfd/mailbox and deferred CQEs; the process shutdown fd is borrowed.
// The issuer performs SQ/CQ work; the joined shutdown coordinator drains residual CQEs.
// Peers post mailbox tags under mail_mu_, whose unlock/lock pairs
// publish payloads before consumption. Native ordering follows liburing's SQ/CQ protocol. Teardown
// requires issuer/peer quiescence before freeing objects named by tags. init reports failure;
// sqe retries one submission when full and can still return null, while callers retain retry work.
class Ring {
public:
    // Legacy supervision cadence. Independent of the shadow park net.
    static constexpr unsigned /* TOMO_TOOL_BIND kWaitTimeoutMs */ kWaitTimeoutMs = 50;

    Ring() = default;
    ~Ring() { shutdown(); }
    Ring(const Ring&) = delete;
    Ring& operator=(const Ring&) = delete;

    bool init(unsigned entries) {
        shutdown_fd_ = signal_doorbell_fd();
        if (g_ring_epoll_mode) {
            // EFD_NONBLOCK so a spurious drain of an already-empty counter cannot park the loop.
            wake_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
            if (wake_fd_ < 0) {
                std::perror("eventfd");
                return false;
            }
            return true;
        }
        int rc = 0;
        {
            std::lock_guard<std::mutex> lock(g_ring_boot_mutex);
            auto& slots = g_boot_rings.rings;
            auto it = std::find_if(slots.begin(), slots.end(), [&](const auto* slot) {
                return slot->issuer == counter_slot_ && slot->entries == entries &&
                       slot->track == track_owned_ &&
                       (slot->cpu < 0 || slot->cpu == sched_getcpu());
            });
            if (counter_slot_ < exec1s_ring_counters.size()) {
                int ring_claim_boot(unsigned, unsigned, bool,
                                    std::vector<BootNativeRing*>::iterator, io_uring&, bool&);
                rc = ring_claim_boot(counter_slot_, entries, track_owned_, it, r_, deferred_);
            } else {
                // Unbound standalone issuers (e.g. the planner) own no worker
                // reservation. They cannot consume one or mask a boot miss.
                rc = slots.empty() ? ring_allocate(entries, r_, track_owned_, false, deferred_)
                                   : -EINVAL;
            }
        }
        if (rc < 0) {
            errno = -rc;  // the boot rendezvous reports the first issuer's phase and cause
            return false;
        }
        inited_ = true;
        if (shutdown_fd_ >= 0) {
            io_uring_sqe* shutdown = io_uring_get_sqe(&r_);
            if (!shutdown) {
                this->shutdown();
                errno = ENOSPC;
                return false;
            }
            io_uring_prep_poll_add(shutdown, shutdown_fd_, POLLIN);
            shutdown->user_data = ur_tag(UrKind::Shutdown, nullptr);
            const int submitted = io_uring_submit(&r_);
            if (submitted < 1) {
                this->shutdown();
                errno = submitted < 0 ? -submitted : EIO;
                return false;
            }
        }
        return true;
    }

    // POST-JOIN FENCE. io_uring CQEs carry raw Client*/buffer pointers and the epoll fallback's
    // mailbox carries the same tagged pointers. Queue teardown must therefore precede destruction
    // of any connection those entries can name. Normal shutdown calls this after every ring
    // issuer has joined; idempotence also supports destructor cleanup and
    // partially initialized boot failures.
    void shutdown() {
        if (inited_) {
            io_uring_queue_exit(&r_);
            inited_ = false;
        }
        if (wake_fd_ >= 0) {
            ::close(wake_fd_);
            wake_fd_ = -1;
        }
        shutdown_fd_ = -1;  // borrowed process doorbell; Ring never closes it
        deferred_cqes_.clear();
        {
            std::lock_guard<std::mutex> lock(mail_mu_);
            mail_.clear();
        }
        raw_callback_active_ = false;
        raw_callback_taken_ = false;
        raw_callback_index_ = 0;
        send_pending_ = false;
    }

    // Registration is task-local. The guard ends on the issuer, before the
    // post-join teardown can call liburing from the coordinator thread. This guard borrows Ring;
    // it must outlive the guard. Registration failure leaves the guard empty; unregister failure
    // aborts. It adds no cross-thread synchronization.
    class RegisteredFd {
        Ring* ring_ = nullptr;

    public:
        explicit RegisteredFd(Ring* ring) {
            if (ring && ring->inited_ && io_uring_register_ring_fd(&ring->r_) == 1) ring_ = ring;
        }
        ~RegisteredFd() {
            if (ring_ && io_uring_unregister_ring_fd(&ring_->r_) != 1) std::abort();
        }
        RegisteredFd(const RegisteredFd&) = delete;
        RegisteredFd& operator=(const RegisteredFd&) = delete;
    };

    // Only fused executor rings opt in. Permanent shutdown/database polls do
    // not represent outstanding data work; IO continues entering every rotation.
    void track_owned_completions() { track_owned_ = true; }
    void note_owned_completion() {
        if (track_owned_) ++owned_completions_;
    }
    unsigned owned_completions() const { return owned_completions_; }
    bool completion_service_needed() const {
        return inited_ &&
               (sq_ready() || owned_completions_ || (IO_URING_READ_ONCE(*r_.sq.kflags) & kWorkFlags));
    }
    // One enter for a ring that nobody waits on. Even a flag that is spent gets it: work that came
    // behind such a flag cannot raise it again. Says whether the worker has to go on for this ring.
    bool serve_completions() {
        const bool sent = sq_ready();
        submit_and_reap();
        return sent || owned_completions_ || buffered_completion_ready();
    }

    // Entries that the kernel has not seen yet, messages to other workers among them.
    bool unsent() const { return inited_ && sq_ready(); }

    // Memory-only hint for an interruptible owner's quantum. Epoll readiness
    // cannot be observed here without a syscall; its socket-only case keeps Q.
    bool long_yield_completion_ready() const {
        return inited_ && (io_uring_cq_ready(&r_) || (IO_URING_READ_ONCE(*r_.sq.kflags) &
                                                      (task_flag_spent_ ? IORING_SQ_CQ_OVERFLOW
                                                                        : kWorkFlags)));
    }
    // Completions taken so far. The epoll engine counts its events in LoopSignals instead.
    unsigned completions_taken() const {
        return wake_fd_ >= 0 || !r_.cq.khead ? 0 : IO_URING_READ_ONCE(*r_.cq.khead);
    }
    bool buffered_completion_ready() const {
        return !deferred_cqes_.empty() || long_yield_completion_ready();
    }

    bool shutdown_complete() const { return !inited_ && wake_fd_ < 0; }

    // enter counts are submit/get-events entries; waits are separate because liburing
    // may satisfy a wait from an already populated CQ without entering the kernel.
    void bind_entry_counters(uint32_t tid, bool executor) {
        counter_slot_ = 2 * tid + executor;
        exec1s_ring_counters[counter_slot_] = {};
    }
    io_uring* raw() { return &r_; }
    bool deferred() const { return deferred_; }

    // >= 0 exactly in epoll mode. The io loop registers it in its epoll set; that is what turns a
    // peer's msg_to() into a return from epoll_wait.
    int wake_fd() const { return wake_fd_; }
    int shutdown_fd() const { return shutdown_fd_; }

    // A request may fail its save and leave the server live. Re-arm from the owning
    // loop's request completion; a terminal completion needs no new subscription.
    // A one-shot poll is already complete at terminal wake, so queue teardown does
    // not leave a multishot subscription retaining ring/socket references at exit.
    __attribute__((noinline)) void rearm_shutdown_poll() {
        if (!inited_ || shutdown_fd_ < 0) return;
        if (io_uring_sqe* poll = sqe()) {
            io_uring_prep_poll_add(poll, shutdown_fd_, POLLIN);
            poll->user_data = ur_tag(UrKind::Shutdown, nullptr);
        } else
            wake_failure("shutdown poll rearm", ENOSPC);
    }

    // Drain the doorbell counter. Level-triggered registration plus this read is deliberate: an
    // edge-triggered eventfd that we forgot to read would go quiet forever, and the price of
    // getting it wrong is a permanently parked io thread.
    void drain_wake_fd() {
        uint64_t counter = 0;
        while (::read(wake_fd_, &counter, sizeof(counter)) ==
               static_cast<ssize_t>(sizeof(counter)));
    }

    // A forced SQ flush is also a SEND-classification boundary. Reap
    // task work on the slow path even if there is no new SQE to submit.
    [[gnu::cold, gnu::noinline]] void flush_full_sq() {
        submit_and_reap();
        send_pending_ = false;
    }

    // Get an SQE on the issuer, submitting once to make space if the ring is full. The second
    // get can still fail, so callers must handle nullptr. Epoll mode has no SQ and returns null;
    // IoLoop selects network submission by engine, and persistence selects its syscall backend.
    io_uring_sqe* sqe() {
        if (__builtin_expect(wake_fd_ >= 0, false)) return nullptr;
        io_uring_sqe* s = io_uring_get_sqe(&r_);
        if (!s) {
            flush_full_sq();
            s = io_uring_get_sqe(&r_);
        }
        return s;
    }

    // A linked pair must not be split by sqe()'s full-ring flush between its two entries.
    void ensure_sq_space(unsigned needed) {
        if (__builtin_expect(wake_fd_ >= 0, false)) return;
        if (io_uring_sq_space_left(&r_) < needed) flush_full_sq();
    }

#ifdef TOMO_PARK_NET_MS
    // Reuse the immutable counter binding. An unbound issuer may post
    // to a bound worker, but it cannot itself preselect a sample.
    ParkSample& sample() const {
        static ParkSample samples[exec1s_ring_counters.size() + 1];
        return samples[counter_slot_];
    }
    // Reserve at prep so a queued wake crossing a socket resume cannot
    // claim the next park. Timestamp just before entering the kernel.
    void stamp_submissions() {
        for (unsigned i = r_.sq.sqe_head; i != r_.sq.sqe_tail; ++i) {
            auto& s = r_.sq.sqes[i & r_.sq.ring_mask];
            if (s.opcode != IORING_OP_MSG_RING || ur_kind(s.user_data) != UrKind::WakeSent)
                continue;
            auto& peer = ur_ptr<Ring>(s.user_data)->sample();
            auto wake = ur_tag(UrKind::Wake, nullptr);
            s.off = wake | peer.submit(s.off ^ wake, ParkSample::clock_ns);
        }
    }
    void finish_sample(int rc, bool epoll_bell) {
        const auto stamp = ParkSample::clock_ns();
        uint64_t ticket = 0;
        bool mixed = false;
        auto inspect = [&](uint64_t tag) {
            if (ur_kind(tag) != UrKind::Wake || ticket || tag == ur_tag(UrKind::Wake, nullptr))
                mixed = true;
            else
                ticket = tag ^ ur_tag(UrKind::Wake, nullptr);
        };
        if (wake_fd_ >= 0) {
            if (epoll_bell) {
                std::lock_guard lock(mail_mu_);
                for (const Mail& mail : mail_) inspect(mail.tag);
            }
        } else if (rc >= 0) {
            unsigned head;
            io_uring_cqe* cqe;
            io_uring_for_each_cqe(&r_, head, cqe) inspect(cqe->user_data);
        }
        sample().finish(stamp, ticket, mixed);
    }
#endif

    // Only the writer's service_ring has a recovery protocol for a failed
    // enter. Other callers have no way to reconstruct the completion stream.
    enum class EnterFailure { Stop, WriterFence };

    int submit() {
        if (__builtin_expect(wake_fd_ >= 0, false)) return 0;
        if (counter_slot_ < 256 && io_uring_sq_ready(&r_))
            ++exec1s_ring_counters[counter_slot_].enters;
#ifdef TOMO_PARK_NET_MS
        stamp_submissions();
#endif
        return check_submission(io_uring_submit(&r_), EnterFailure::Stop);
    }

    // Issuer only, once io_uring_enter has returned an error no retry can clear. Queued entries
    // the kernel has not consumed still name the caller's descriptors and buffers, and a later
    // enter would run them. Make them no-ops in place: should this ring ever run again, their
    // completions carry the same user_data and touch nothing.
    unsigned withdraw_unsubmitted(UrKind kind) {
        if (wake_fd_ >= 0 || !r_.sq.khead) return 0;
        unsigned withdrawn = 0;
        for (unsigned at = IO_URING_READ_ONCE(*r_.sq.khead); at != r_.sq.sqe_tail; ++at) {
            io_uring_sqe& entry = r_.sq.sqes[at & r_.sq.ring_mask];
            const uint64_t tag = entry.user_data;
            if (ur_kind(tag) != kind) continue;
            std::memset(static_cast<void*>(&entry), 0, sizeof(entry));
            entry.opcode = IORING_OP_NOP;
            entry.user_data = tag;
            ++withdrawn;
        }
        return withdrawn;
    }

    // Submit and request pending completion work. DEFER_TASKRUN needs an event-requesting enter:
    // a plain submit followed by CQ inspection can leave completed work deferred until the loop
    // next parks. submit_and_get_events lets a busy loop reap it without waiting for idleness.
    template <bool ClearSendClassification = false>
    int submit_and_reap(EnterFailure failure = EnterFailure::Stop) {
        if constexpr (ClearSendClassification) send_pending_ = false;
        if (__builtin_expect(wake_fd_ >= 0, false)) return 0;
        if (counter_slot_ < 256) ++exec1s_ring_counters[counter_slot_].enters;
#ifdef TOMO_PARK_NET_MS
        stamp_submissions();
#endif
        const int rc = check_submission(io_uring_submit_and_get_events(&r_), failure);
        note_task_flag();
        return rc;
    }

    // For completion-only pumps and tests. Stop has its own descriptor on each backend.
    template <bool ClearSendClassification = false>
    int submit_and_wait(unsigned want = 1, unsigned timeout_ms = kWaitTimeoutMs,
                        int database_fd = -1) {
        return submit_and_wait_ns<ClearSendClassification>(want, timeout_ms * 1000000ull,
                                                           database_fd);
    }

    static constexpr uint64_t kNoTimeout = UINT64_MAX;  // only a completion ends the wait
    template <bool ClearSendClassification = false>
    int submit_and_wait_ns(unsigned want, uint64_t timeout_ns, int database_fd = -1,
                           EnterFailure failure = EnterFailure::Stop) {
        const timespec interval{static_cast<time_t>(timeout_ns / 1000000000),
                                static_cast<long>(timeout_ns % 1000000000)};
        const bool timed = timeout_ns != kNoTimeout;
        if constexpr (ClearSendClassification) send_pending_ = false;
        if (__builtin_expect(wake_fd_ >= 0, false)) {
            pollfd waits[3] = {
                {wake_fd_, POLLIN, 0}, {shutdown_fd_, POLLIN, 0}, {database_fd, POLLIN, 0}};
            const nfds_t count = database_fd >= 0 ? 3 : (shutdown_fd_ >= 0 ? 2 : 1);
            const int n = poll_result("ppoll(wake)",
                                      ::ppoll(waits, count, timed ? &interval : nullptr, nullptr));
            for (nfds_t i = 0; n > 0 && i < count; ++i)
                if (waits[i].revents & (POLLNVAL | POLLERR | POLLHUP))
                    transport_failure("ppoll(wake)", waits[i].revents & POLLNVAL ? EBADF : EIO);
            if (n > 0 && (waits[0].revents & POLLIN)) drain_wake_fd();
            return n < 0 ? 0 : n;
        }
        if (counter_slot_ < 256) ++exec1s_ring_counters[counter_slot_].waits;
        __kernel_timespec ts{};
        ts.tv_sec = interval.tv_sec;
        ts.tv_nsec = interval.tv_nsec;
        // cqe_ptr is written through UNCONDITIONALLY by liburing — passing nullptr segfaults inside
        // the library rather than returning an error. The value is then ignored here on purpose:
        // completions are drained by for_each_cqe, which advances the ring once for the whole batch.
        io_uring_cqe* cqe = nullptr;
#ifdef TOMO_PARK_NET_MS
        stamp_submissions();
#endif
        const int rc = check_submission(
            io_uring_submit_and_wait_timeout(&r_, &cqe, want, timed ? &ts : nullptr, nullptr),
            failure);
        note_task_flag();
        return rc;
    }

    // Batch-drain completions. `fn(cqe)` per completion; the ring advances once at the end, which
    // is a single store rather than one per completion.
    template <typename Fn>
    unsigned for_each_cqe(Fn&& fn) {
        unsigned n = 0;
        const bool mail = wake_fd_ >= 0;
        if (__builtin_expect(mail, false)) take_mail();
        while (!deferred_cqes_.empty()) {
            io_uring_cqe cqe = deferred_cqes_.back();
            deferred_cqes_.pop_back();
            fn(&cqe);
            n++;
        }
        if (__builtin_expect(mail, false)) return n;
        io_uring_cqe* cqe;
        unsigned head, raw = 0;
        raw_callback_active_ = true;
        raw_callback_taken_ = false;
        io_uring_for_each_cqe(&r_, head, cqe) {
            raw++;
            raw_callback_index_ = raw;
            account_owned_completion(cqe);
            fn(cqe);
            if (raw_callback_taken_) break;
        }
        raw_callback_active_ = false;
        if (raw && !raw_callback_taken_) io_uring_cq_advance(&r_, raw);
        raw_callback_taken_ = false;
        raw_callback_index_ = 0;
        // NODROP can hold completions outside the mapped CQ. Give them
        // space before GETEVENTS. The next finite pass owns the new batch.
        if (raw && inited_ && (IO_URING_READ_ONCE(*r_.sq.kflags) & IORING_SQ_CQ_OVERFLOW))
            submit_and_reap();
        n += raw;
        return n;
    }

    // A persistence command can deliberately occupy its IO owner (SAVE and the AOF rewrite mark).
    // It still has to reap its own CQEs under DEFER_TASKRUN, but must not consume unrelated recv/send
    // completions whose callbacks live in IoLoop. The filter handles matching CQEs and retains the
    // rest for the loop's next ordinary for_each_cqe pass.
    template <typename Fn>
    unsigned for_each_cqe_filtered(Fn&& fn) {
        const auto filter = [&] {
            const size_t all = deferred_cqes_.size();
            std::vector<io_uring_cqe> keep;
            keep.reserve(all);
            for (size_t i = all; i--;)
                if (!fn(&deferred_cqes_[i])) keep.push_back(deferred_cqes_[i]);
            deferred_cqes_.assign(keep.rbegin(), keep.rend());
            return static_cast<unsigned>(all - keep.size());
        };
        // Epoll mode: the ends of syncs are in the mailbox (persist/syncer.h), among other messages. The others
        // wait for the next ordinary pass, which must come: whoever waits here may have emptied the bell that
        // announced them.
        if (__builtin_expect(wake_fd_ >= 0, false)) {
            take_mail();
            const unsigned found = filter();
            if (!deferred_cqes_.empty()) ring_bell();
            return found;
        }
        // A blocking SAVE can enter here from inside the recv CQE callback that invoked it. Retire
        // that already-processed prefix before looking at the CQ and tell the outer batch to stop;
        // otherwise the current recv CQE is copied into deferred_cqes_ and delivered a second time.
        if (raw_callback_active_ && !raw_callback_taken_) {
            io_uring_cq_advance(&r_, raw_callback_index_);
            raw_callback_taken_ = true;
        }
        unsigned consumed = filter();

        std::vector<io_uring_cqe> late;
        io_uring_cqe* cqe;
        unsigned head, raw = 0;
        io_uring_for_each_cqe(&r_, head, cqe) {
            account_owned_completion(cqe);
            if (fn(cqe))
                consumed++;
            else
                late.push_back(*cqe);
            raw++;
        }
        deferred_cqes_.insert(deferred_cqes_.begin(), late.rbegin(), late.rend());
        if (raw) {
            io_uring_cq_advance(&r_, raw);
            if (inited_ && (IO_URING_READ_ONCE(*r_.sq.kflags) & IORING_SQ_CQ_OVERFLOW))
                submit_and_reap();
        }
        return consumed;
    }

    // SEND-bearing batches are latency carrying: a request/response client cannot create the next
    // arrival until this SQE reaches the kernel. Track that scheduling classification separately
    // from liburing's own count of queued SQEs.
    template <bool Classify>
    void note_send_pending() {
        if constexpr (Classify) send_pending_ = true;
    }
    bool send_pending() const { return send_pending_; }

    // Schedule boundaries occasionally need to know whether a later stage prepared real SQEs.
    // Query liburing's tail/head state at those boundaries, without a per-SQE shadow counter.
    unsigned sq_ready() const {
        return __builtin_expect(wake_fd_ >= 0, false) ? 0 : io_uring_sq_ready(&r_);
    }

    // A plain wake batches with the issuer's other SQEs. Preserve the
    // destination on the issuer CQE until delivery is known. The destination
    // outlives all issuers (post-join teardown). A payload-bearing epoch
    // broadcast needs a definite answer now, before counting its recipients.
    bool msg_to(Ring& target, uint64_t tag) {
        if (__builtin_expect(target.wake_fd_ >= 0, false)) return target.post_mail(tag);
        if (tag != ur_tag(UrKind::Wake, nullptr)) {
            if (sq_ready()) submit();
            return target.direct_message(tag);
        }
        io_uring_sqe* s = sqe();
        if (!s) return target.direct_message(tag);
#ifdef TOMO_PARK_NET_MS
        tag |= target.sample().offer();
#endif
        io_uring_prep_msg_ring(s, target.r_.ring_fd, 0, tag, 0);
        s->user_data = ur_tag(UrKind::WakeSent, &target);
        note_owned_completion();
        return true;
    }

    // Epoll mode: a request that this worker has given to another thread is done (persist/syncer.h).
    void post_completion(uint64_t tag, int result) { post_mail(tag, result); }

    // Cold publishers without an issuer (configuration and deadline
    // changes) must never touch a peer's SINGLE_ISSUER submission queue.
    void interrupt() {
        const auto tag = ur_tag(UrKind::Wake, nullptr);
        if (wake_fd_ >= 0)
            post_mail(tag);
        else
            direct_message(tag);
    }

private:
    [[noreturn, gnu::cold]] static void wake_failure(const char* operation, int error) {
        std::fprintf(stderr, "fatal: %s failed for worker doorbell: %s\n", operation,
                     std::strerror(error));
        std::abort();
    }

    // IORING_REGISTER_SEND_MSG_RING (Linux UAPI, missing from older
    // liburing headers) posts synchronously, with no source SQ or CQ.
    // Pre-support kernels can still send MSG_RING using a private issuer.
    [[gnu::cold, gnu::noinline]] bool direct_message(uint64_t tag) {
        constexpr unsigned send_msg_ring = 31;
        io_uring_sqe message{};
        io_uring_prep_msg_ring(&message, r_.ring_fd, 0, tag, 0);
        int rc;
        do rc = io_uring_register(-1, send_msg_ring, &message, 1);
        while (rc == -EINTR);
        if (rc == 0) return true;
        // No registered send took effect. One message, one completion,
        // independent of the capacity or state of the original issuer.
        io_uring rescue{};
        rc = io_uring_queue_init(1, &rescue, 0);
        if (rc < 0) wake_failure("alternate issuer creation", -rc);
        *io_uring_get_sqe(&rescue) = message;
        do rc = io_uring_submit_and_wait(&rescue, 1);
        while (rc == -EINTR);
        io_uring_cqe* done = nullptr;
        if (rc >= 0) rc = io_uring_peek_cqe(&rescue, &done);
        if (rc == 0) rc = done->res;
        io_uring_queue_exit(&rescue);
        if (rc < 0) wake_failure("alternate MSG_RING", -rc);
        return true;
    }

    // Neither SQPOLL nor concurrent submission is allowed here. After
    // enter, khead separates accepted SQEs from the unconsumed suffix.
    // Replace an unsent doorbell with a NOP retaining its accounting CQE.
    // The original enter status still reaches its owner (including AOF).
    [[gnu::noinline]] void rescue_submissions() {
        for (unsigned i = IO_URING_READ_ONCE(*r_.sq.khead); i != r_.sq.sqe_tail; ++i) {
            auto& s = r_.sq.sqes[i & r_.sq.ring_mask];
            if (s.opcode != IORING_OP_MSG_RING || ur_kind(s.user_data) != UrKind::WakeSent)
                continue;
            auto* peer = ur_ptr<Ring>(s.user_data);
            const auto tag = s.user_data;
            io_uring_prep_nop(&s);
            s.user_data = tag;
            peer->interrupt();
        }
    }

    // liburing has already published the tail, including on a short enter.
    // Re-enter on this issuer with the original unconsumed suffix. Never copy
    // SQEs, manufacture CQEs, or restart a timed wait with its old interval.
    [[gnu::cold, gnu::noinline]] int reconcile_submission(int rc, EnterFailure failure) {
        int submitted = 0;
        for (;;) {
            const unsigned left = r_.sq.khead ? io_uring_sq_ready(&r_) : 0;
            if (rc < 0 && rc != -EINTR) {
                if (left) rescue_submissions();
                // Drain the CQ before trying again under pressure. sq_ready()
                // remains a level in the recheck before sleep until the issuer succeeds.
                if (rc == -ETIME || rc == -EBUSY || rc == -EAGAIN || rc == -ENOMEM ||
                    failure == EnterFailure::WriterFence)
                    return rc;
                transport_failure("io_uring_enter", -rc);
            }
            if (rc > 0) submitted += rc;
            if (!left) return submitted ? submitted : rc;
            if (counter_slot_ < 256) ++exec1s_ring_counters[counter_slot_].enters;
            const bool interrupted = rc == -EINTR;
            rc = io_uring_submit_and_get_events(&r_);
            if ((rc == 0 || (interrupted && rc == -EINTR)) && io_uring_sq_ready(&r_) == left) {
                // No progress possible in this pass. Service completions and
                // leave the socket tags pinned for the next submission.
                rescue_submissions();
                return rc ? rc : -EAGAIN;
            }
        }
    }

    int check_submission(int rc, EnterFailure failure) {
        if (__builtin_expect(rc >= 0 && !io_uring_sq_ready(&r_), true)) return rc;
        return reconcile_submission(rc, failure);
    }

    // The kernel queues finished work first and raises TASKRUN after that. An enter in between takes
    // the work, and the flag stays up with nothing behind it: only an enter that finds work lowers it.
    // So a flag that an enter leaves up without bringing anything is spent and keeps nobody awake.
    // Nothing gets lost by that: a wait looks for the work itself, not for the flag.
    void note_task_flag() {
        task_flag_spent_ = !io_uring_cq_ready(&r_) &&
                           (IO_URING_READ_ONCE(*r_.sq.kflags) & IORING_SQ_TASKRUN);
    }

    void account_owned_completion(io_uring_cqe* cqe) {
        const auto kind = ur_kind(cqe->user_data);
        if (track_owned_ &&
            (kind == UrKind::WakeSent || kind == UrKind::AofIo || kind == UrKind::SnapshotIo)) {
            if (!owned_completions_) std::abort();
            --owned_completions_;
        }
        if (kind == UrKind::WakeSent) {
            if (__builtin_expect(cqe->res < 0, false)) ur_ptr<Ring>(cqe->user_data)->interrupt();
            cqe->user_data = ur_tag(UrKind::Wake, nullptr);
        }
    }
    // Publish the tag once. EINTR retries only the bell. EAGAIN on this
    // nonblocking eventfd means a readable count already covers the tag.
    struct Mail {
        uint64_t tag;
        int result;
    };
    bool post_mail(uint64_t tag, int result = 0) {
        {
            std::lock_guard<std::mutex> lock(mail_mu_);
            mail_.push_back({tag, result});
#ifdef TOMO_PARK_NET_MS
            if (tag == ur_tag(UrKind::Wake, nullptr))
                mail_.back().tag |= sample().submit(sample().offer(), ParkSample::clock_ns);
#endif
        }
        ring_bell();
        return true;
    }
    void ring_bell() {
        const uint64_t one = 1;
        ssize_t n;
        do n = ::write(wake_fd_, &one, sizeof(one));
        while (n < 0 && errno == EINTR);
        if (n != sizeof(one) && !(n < 0 && errno == EAGAIN))
            wake_failure("eventfd write", n < 0 ? errno : EIO);
    }

    // Hand the mailbox back shaped as CQEs so both loops' on_cqe switches are engine-blind. res is zero
    // for a message, which is what a msg_ring completion carries anyway.
    void take_mail() {
        std::lock_guard<std::mutex> lock(mail_mu_);
        if (mail_.empty()) return;
        std::vector<io_uring_cqe> line(mail_.size());
        for (size_t i = 0; i < mail_.size(); ++i) {
            io_uring_cqe& cqe = line[mail_.size() - 1 - i];
            cqe.user_data = mail_[i].tag;
            cqe.res = mail_[i].result;
        }
        deferred_cqes_.insert(deferred_cqes_.begin(), line.begin(), line.end());
        mail_.clear();
    }

    io_uring r_{};
    // Set at start and stop only; they share a byte so that the ring keeps its size.
    bool inited_ : 1 = false;
    bool track_owned_ : 1 = false;
    bool task_flag_spent_ = false;  // note_task_flag()
    bool deferred_ = true;
    bool send_pending_ = false;
    static constexpr unsigned kWorkFlags = IORING_SQ_TASKRUN | IORING_SQ_CQ_OVERFLOW;
    uint32_t owned_completions_ = 0;
    // What a wait inside a command did not want (for_each_cqe_filtered), and what was taken from the mailbox. The
    // next one is at the back. One of these can bring a command that waits like that too, and what it waits for
    // can stand behind it. So each one leaves the line before its callback, and the rest stays in sight.
    std::vector<io_uring_cqe> deferred_cqes_;
    bool raw_callback_active_ = false;
    bool raw_callback_taken_ = false;
    uint16_t counter_slot_ = 256;  // two-byte alignment hole
    unsigned raw_callback_index_ = 0;
    // Epoll-mode doorbell state. -1 in uring mode, which is the single test every method above
    // branches on; the mailbox remains empty there, though its vector and mutex are constructed.
    int wake_fd_ = -1;
    int shutdown_fd_ = -1;  // borrowed from main; never drained or closed by a Ring
    std::mutex mail_mu_;
    std::vector<Mail> mail_;
};

}  // namespace tomo
