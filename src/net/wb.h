// Reply retirement, staging and socket sending for each IoLoop's WbEngine. The connection's
// current IO owner sends its output, preserving reply order and one in-flight send per socket.
// The engine borrows Ring/callback state; Client owns output buffers and send iovecs, and the
// shard release callback returns borrowed values after completion or teardown.
//
// io_uring submits sends whose results arrive as CQEs; epoll performs nonblocking syscalls and
// accounts their immediate results. Both preserve staging order and borrow lifetimes. Hot paths
// specialize kEp at compile time; cold CLIENT REPLY and TLS-close entry points dispatch on epoll_.
//
// WHY EPOLL DOES NOT REUSE on_send_complete. That handler ends in "resubmit -> pump", which under
// io_uring means "queue another SQE and return". Called synchronously it would mean "syscall again,
// right now, from inside the accounting for the previous syscall" -- and on EAGAIN, which is the
// normal steady state of a backed-up socket, it would recurse until the stack ran out. The epoll
// pump is therefore an explicit loop with EAGAIN as its exit, and it stops leaving the connection
// staged; the EPOLLOUT edge (armed once at accept, never re-armed) is what resumes it.
#pragma once
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <deque>
#include <string>
#include <sys/socket.h>
#include <unordered_map>
#include "conn.h"
#include "send_turn.h"
#include "epoll.h"
#include "resp.h"  // format_reply_code: the owner's half of the coded reply
#include "tls.h"
#include "transport.h"
#include "uring.h"
#include "../core/signal.h"
#include "../core/wblat.h"

#if TOMO_STRICT_BUILD
#define TOMO_WB_POST_DRAIN(c) (plain_hold_fn_ != nullptr)
#else
#define TOMO_WB_POST_DRAIN(c) (c.rob().plain_hold().live())
#endif

namespace tomo {

// With no segment queue or borrow, render a code directly into the
// fill frontier. With a queue, stage its bytes before any spill and borrow.
// Keep scratch and growth out of the hot retire lambda.
template <bool TrackOutput>
__attribute__((noinline)) void stage_coded_reply(Client& conn, Op& op) {
    char* dst = conn.reserve_fill(kReplyCodeMax);
    if (!dst) [[unlikely]]
        return;
    const uint32_t n = format_reply_code(dst, op.reply_code_, op.reply_ival_);
    if constexpr (TrackOutput)
        conn.commit_fill(n);
    else
        conn.fill_buf().commit_raw(n);
}
// Per-IoLoop sender: the current IO role drives replies; shutdown_clients_after_join also
// drains completions and ready replies on the coordinator with joined-owner callbacks.
// bind installs borrowed Ring,
// callback contexts, limit state, clock and signals, all of which must outlive use. Client owns
// the bytes/iovecs; this engine owns deferred push frames and acquires completed Ops via Rob::drain.
// Staging preserves frame boundaries; a send CQE or synchronous result releases consumed borrows.
// SQE shortage/WANT/EAGAIN leaves output for retry, fatal sends reach the caller through completion
// results or send_failed_, and the limit callback can close the client. Container allocation can
// throw; buffer allocation behavior belongs to Client/SmallBuf. There is no internal sender lock.
class WbEngine {
    // Owned frame bytes grouped behind an exclusive ROB issue frontier. The enclosing IO-owned
    // queue releases them after flush_id reaches after, including during joined shutdown cleanup.
    struct DeferredOob {
        uint64_t after = 0;  // exclusive ROB issue frontier preceding these frames
        output_limit::HeldFrame frame;
    };
    struct DeferredOobQueue {
        using Alloc = client_storage::QueueAllocator<DeferredOob>;
        size_t storage = 0;
        std::deque<DeferredOob, Alloc> frames{Alloc(storage)};
        uint64_t bytes = 0;
    };

public:
    using ReleaseFn = void (*)(void*, int32_t, const char*);
    using RetireFn = void (*)(void*, Client&, Op&);
    using PlainHoldFn = void (*)(void*, Client&);
    using LimitFn = bool (*)(void*, Client&);

    // Cold tracking FLUSH delivery can use the boundary before reply assembly.
    bool retiring(const Client& c) const { return draining_ == &c; }

    void bind_plain_hold(PlainHoldFn fn) {
        if (!fn) std::abort();
        plain_hold_fn_ = fn;
    }

    void bind(Ring* ring, void* release_ctx, ReleaseFn release_fn, void* retire_ctx,
              RetireFn retire_fn, const std::atomic<uint8_t>* limit_armed, void* limit_ctx,
              LimitFn limit_fn, const uint32_t* cached_now_s, LoopSignals* tls_signals) {
        if (!ring || !release_fn || !retire_fn || !limit_armed || !limit_fn || !cached_now_s ||
            !tls_signals)
            std::abort();
        turn_ = {};
        again_ = nullptr;
        epoll_ = g_ring_epoll_mode;
        ring_ = ring;
        release_ctx_ = release_ctx;
        release_fn_ = release_fn;
        retire_ctx_ = retire_ctx;
        retire_fn_ = retire_fn;
        limit_armed_ = limit_armed;
        limit_ctx_ = limit_ctx;
        limit_fn_ = limit_fn;
        cached_now_s_ = cached_now_s;
        tls_signals_ = tls_signals;
    }

    // Only while the IO loop runs. After join bind() restores the ordinary
    // drain, since the ready list will no longer be served.
    void bind_send_turn(PlainHoldFn again) {
        again_ = again;
        turn_.start(::sysconf(_SC_PAGESIZE));
    }
    uint32_t turn_bytes() const { return turn_.bytes; }

    // Retirement and completion use the installed indirect callback.
    void bind_release(void* context, ReleaseFn release) {
        release_ctx_ = context;
        release_fn_ = release;
    }

    size_t deferred_storage(Client& c) const {
        auto it = oob_defer_.find(&c);
        // Frame heap is already held in Client::held_storage_.
        return it == oob_defer_.end() ? 0 : client_storage::node(oob_defer_) + it->second.storage;
    }

    Ring& ring() { return *ring_; }
    // Only cold, non-templated send sites consult this boot-latched fallback. Hot paths carry the
    // pipeline-1 classifier as a template argument.
    void set_cold_send_classification(bool enabled) { classify_cold_sends_ = enabled; }

    // ---- OUT-OF-BAND FRAMES WAITING FOR EARLIER-ISSUED REPLIES ----------------------------------
    //
    // A retire callback calls back into the loop: cross-shard assembly (assemble_mget stages
    // [array header][borrow][...] into the segment queue and leaves the reply's TAIL in the Op),
    // then the notification/tracking hook, which can synthesise a pub/sub delivery, a tracking
    // invalidation or a MONITOR line for the very connection being drained. At that instant the
    // connection's newest reply is only PARTIALLY staged, so Client::append_oob's frame-boundary
    // argument does not hold and appending would splice the frame into the middle of it.
    //
    // The same parking is also required before a drain when this connection's ROB is busy. Putting
    // the frame straight into the segment queue is a safe frame boundary, but that queue precedes
    // replies which have not retired yet: an SSUBSCRIBE delivery can then overtake its own ack.
    // Each parked frame therefore records the current dispatch frontier and flushes only after a
    // drain has staged replies through that frontier. Frames from different connections, and from
    // different frontiers on one connection, need separate queue entries.
    //
    // Inside this connection's drain deferral is unconditional because reply staging may be partial.
    // No frame passes one that is parked: the caller serves the connection next, which stages both.
    bool defer_oob(Client& c, const char* a, size_t an, const char* b = nullptr, size_t bn = 0) {
        const uint64_t after = c.rob().dispatch_id();
        if (draining_ != &c && oob_frontier(c) == after &&
            (oob_defer_.empty() || !oob_defer_.contains(&c)))
            return false;
        try {
            DeferredOobQueue& queue = oob_defer_[&c];
            auto& frames = queue.frames;
            if (frames.empty() || frames.back().after != after)
                frames.push_back(DeferredOob{after, {}});
            frames.back().frame.append(c, a, an, b, bn);
            queue.bytes += an + bn;
        } catch (const std::bad_alloc&) {
            c.fail_output();
        }
        return true;
    }

    // A subscription ends with this reply. What is parked came while it stood, after the replies before this one, and goes
    // in front of the confirmation: a RESP2 client takes whatever comes later for the reply to its next command.
    void take_oob(Client& c, Op& op) {
        if (__builtin_expect(oob_defer_.empty(), true)) return;
        const auto found = oob_defer_.find(&c);
        if (found == oob_defer_.end()) return;
        for (auto& parked : found->second.frames) {
            parked.frame.release(c);
            op.sink().append(parked.frame.bytes.data(), parked.frame.bytes.size());
        }
        oob_defer_.erase(found);
    }

    uint64_t deferred_output_bytes(const Client& c) const {
        const auto found = oob_defer_.find(const_cast<Client*>(&c));
        return found == oob_defer_.end() ? 0 : found->second.bytes;
    }
    void bind_limit_refresh(void (*fn)(void*, Client&)) { refresh_limit_ = fn; }

    // Refresh before growing staging. A batch can cross the hard limit in
    // held loans alone. Drain still owns all effects and release callbacks.
    void preflight_output(Client& c) {
        c.start_obuf_tracking();
        if (refresh_limit_) refresh_limit_(limit_ctx_, c);
        auto& a = c.output_account();
        const uint64_t hard = a.hard.load(std::memory_order_relaxed);
        if ((hard && c.pending_output_bytes() >= hard) ||
            a.refused.load(std::memory_order_acquire)) {
            a.refused.fetch_or(output_limit::Account::kLimit, std::memory_order_relaxed);
            c.fail_output();
        }
    }

    // Class bits share the existing live armed byte. Read on every serve, so CONFIG SET
    // cannot leave an unlimited decision cached across its committed publication.
    __attribute__((always_inline)) bool output_limit_armed(const Client& c) {
        const uint8_t armed = limit_armed_->load(std::memory_order_acquire);
        const bool enabled = armed & (c.subscriber_mode() ? 2 : 1);
        if (enabled)
            ++stats_.limit_checks;
        else
            ++stats_.limit_bypasses;
        return enabled;
    }

    // Retire the completed in-order prefix, stage its bytes and try sending on the connection's
    // IO owner. Both ROB frontiers belong to that owner; workers publish individual Done states.
    // Return whether retirement, deferred-frame flushing, limit handling or sending did work.
    template <bool kEp = false, bool ClassifySend = false, bool Coded = false>
    bool serve(Client& c) {
        if (__builtin_expect(output_limit_armed(c), false))
            return serve_output_limited<false, kEp, true, ClassifySend, Coded>(c);
        return serve_impl<false, false, kEp, true, ClassifySend, Coded>(c);
    }

    // Micro-pipeline retirement half. It drains exactly the same in-order prefix and stages the
    // same buffers/segments as serve(), but deliberately leaves SQE construction to pump().
    template <bool kEp = false, bool Coded = false>
    bool prepare(Client& c, bool& submit_allowed) {
        submit_allowed = true;
        if (__builtin_expect(output_limit_armed(c), false))
            return serve_output_limited<false, kEp, false, false, Coded>(c, &submit_allowed);
        return serve_impl<false, false, kEp, false, false, Coded>(c, &submit_allowed);
    }

    // kTLS uses the ordinary plaintext staging and send path. This separate instantiation only
    // enforces/counts the TLS no-borrow contract; plaintext clients pay no TLS mode test.
    template <bool kEp = false, bool ClassifySend = false, bool Coded = false>
    bool serve_ktls(Client& c) {
        if (__builtin_expect(output_limit_armed(c), false))
            return serve_output_limited<true, kEp, true, ClassifySend, Coded>(c);
        return serve_impl<false, true, kEp, true, ClassifySend, Coded>(c);
    }

    template <bool kEp = false, bool Coded = false>
    bool prepare_ktls(Client& c, bool& submit_allowed) {
        submit_allowed = true;
        if (__builtin_expect(output_limit_armed(c), false))
            return serve_output_limited<true, kEp, false, false, Coded>(c, &submit_allowed);
        return serve_impl<false, true, kEp, false, false, Coded>(c, &submit_allowed);
    }

    // The IO owner selects this userspace TLS variant for clients with an OpenSSL engine;
    // plaintext clients use serve()/pump(), and kTLS uses the no-borrow specialization above.
    template <bool kEp = false, bool ClassifySend = false, bool Coded = false>
    bool serve_tls(Client& c, TlsConn& tls) {
        if (__builtin_expect(output_limit_armed(c), false))
            return serve_tls_output_limited<kEp, true, ClassifySend, Coded>(c, tls);
        return serve_tls_impl<false, kEp, true, ClassifySend, Coded>(c, tls);
    }

    template <bool kEp = false, bool Coded = false>
    bool prepare_tls(Client& c, TlsConn& tls, bool& submit_allowed) {
        submit_allowed = true;
        if (__builtin_expect(output_limit_armed(c), false))
            return serve_tls_output_limited<kEp, false, false, Coded>(c, tls, &submit_allowed);
        return serve_tls_impl<false, kEp, false, false, Coded>(c, tls, &submit_allowed);
    }

    // THE ENGINE'S ONE ESCALATION CHANNEL. Under io_uring a fatal send error is reported by
    // on_send_complete returning false and the io loop closing the connection right there. A
    // synchronous send has no such return path to ride -- it happens several frames inside
    // serve()/drive_tls() -- so it latches here and the io loop consumes it immediately after each
    // epoll-instantiated serve/pump site. Consuming clears it: a stale bit would close the NEXT
    // connection served, which is exactly the class of bug this must not introduce.
    bool take_send_failure() {
        const bool failed = send_failed_;
        send_failed_ = false;
        return failed;
    }

    // An IO reentry scope temporarily owns this existing one-slot latch. Restore
    // an enclosing transport's failure after its restricted work has returned.
    void restore_send_failure(bool failed) { send_failed_ |= failed; }

    // CLIENT REPLY OFF/SKIP and CLIENT TRACKING use the cold climon serving path when armed.
    // serve() uses its separate template instantiations without consulting these per-op marks.
    //
    // PER-OP, and that is the point. Suppression cannot be decided per connection: a pipelined
    // `CLIENT REPLY SKIP; PING; PING` retires all three in ONE drain, and a per-connection
    // decision would swallow both PONGs. The mark is made by the io thread's armed gate before
    // dispatch, so each op carries its own answer here. The per-connection reply mode only
    // SELECTS this variant (climon_reply_suppressed), and the hot serve never reads the mark, so
    // the mode must outlive every marked op: CLIENT REPLY ON and RESET leave OFF through the
    // SkipNow drain state (climon.cc) instead of dropping to ON while marked ops are in flight.
    //
    // Special command state MUST still be surrendered through retire_fn_ even when the bytes are
    // dropped, or scatter/blocking/MULTI/notification state leaks and cross-shard groups never
    // complete. A borrowed value that survives retire_fn_ is returned to its owning shard instead
    // of being sent. Direct-reply bytes live in the fill buffer's spare capacity and are simply
    // never committed.
    //
    // retire_fn_ is the SPECIAL retire here exactly as in the hot serve body: only an op that
    // carries special state (zc_ptr) reaches it. CLIENT TRACKING connections also take this drain,
    // and their PLAIN reads -- even a small GET -- enroll at in-order retirement through that hook
    // (IoLoop::tracking_retire_read). The caller decides per connection: `retire_plain` is true for
    // a tracking connection only, so a reply-suppressed connection without tracking never pays a
    // hook call for a plain op.
    __attribute__((noinline, cold)) bool serve_suppressing(Client& c, bool retire_plain) {
        return serve_suppressing_impl(c, true, nullptr, retire_plain);
    }

    __attribute__((noinline, cold)) bool prepare_suppressing(Client& c, bool& submit_allowed,
                                                             bool retire_plain) {
        submit_allowed = true;
        return serve_suppressing_impl(c, false, &submit_allowed, retire_plain);
    }

private:
    // Drain/stage on the IO owner after bind, applying each Op's suppression mark while still
    // surrendering command state through retire_fn_. Rob::drain's Done acquire orders reply data;
    // newly staged borrows are either sent or returned through release. retire_plain enables the
    // tracking hook for plain Ops. Limit closure clears submit_allowed when supplied; otherwise
    // submit selects immediate pumping. Partial sends/SQE shortage retain output for retry, and
    // the result reports work rather than successful delivery. Failed sinks close after the drain.
    __attribute__((noinline, cold)) bool serve_suppressing_impl(Client& c, bool submit,
                                                                bool* submit_allowed,
                                                                bool retire_plain) {
        stats_.serves++;
        Client& conn = c;
        const bool track_output = output_limit_armed(c);
        if (track_output)
            preflight_output(conn);
        else
            conn.stop_obuf_tracking();
        bool limit_refresh = false;
        draining_ = &c;
        const uint32_t retired = c.rob().drain([&](Op& op) {
            // A retire hook may stage THIS op's own bytes before the skip is consulted: cross-
            // shard MGET assembly seals the fill buffer, then appends the array header, every
            // borrowed bulk and its CRLF to the segment queue. Record the queue frontier first so
            // a suppressed op can take exactly those back instead of leaking a partial array.
            const uint32_t segments_before = conn.output_list_length();
            const bool fill_was_staged = conn.has_pending_fill();
            // A tracking connection retires every op through the hook, so even a small GET
            // enrolls its read at retirement, in connection order. Every other connection
            // keeps the special-only contract shared with the hot serve body.
            if (op.zc_ptr || retire_plain) {
                retire_fn_(retire_ctx_, conn, op);
                limit_refresh = true;
            }
            op.finish_output();
            if (op.reply_skip()) {
                if (op.zc_ptr && op.zc_shard >= 0) release(op.zc_shard, op.zc_ptr);
                // Everything past the frontier is this op's reply -- except the seal, which moved
                // OLDER fill bytes into the queue and must stay. It exists iff the fill buffer
                // went from staged to empty across the hook; nothing else empties it mid-drain.
                const uint32_t keep =
                    segments_before + ((fill_was_staged && !conn.has_pending_fill()) ? 1u : 0u);
                conn.truncate_segments(
                    keep, [&](int32_t shard, const char* ptr) { release(shard, ptr); });
                return;
            }
            if (discard_failed_reply(conn, op)) return;
            if (op.zc_ptr) {
                conn.seal_fill_segment();
                if (op.reply_code_) stage_code_segment(conn, op);
                conn.append_loan_header(op);
                if (conn.is_tls()) {
                    conn.append_buf_segment(op.zc_ptr, op.zc_len);
                    release(op.zc_shard, op.zc_ptr);
                    note_zc_suppressed_tls();
                } else if (!conn.append_borrow_segment(op.zc_ptr, op.zc_len, op.zc_shard)) {
                    release(op.zc_shard, op.zc_ptr);
                }
                conn.append_loan_crlf();
                return;
            }
            // A suppressed op ahead of this one may have left uncommitted direct bytes at the
            // fill frontier; this op's direct region was handed out at the same offset only if
            // nothing was staged, so committing here stays correct.
            if (conn.has_pending_segments() || conn.transferable(op)) {
                conn.seal_fill_segment();
                if (op.reply_code_) stage_code_segment(conn, op);
                conn.append_reply_segment(op);
            } else {
                // A coded reply is rendered straight into the fill frontier: no temporary, and a
                // compile-time length instead of the runtime-length memcpy op.reply needed.
                if (op.reply_code_)
                    stage_coded_reply<true>(conn, op);
                else if (op.direct_len)
                    conn.commit_fill(op.direct_len);
                if (!op.reply.empty()) conn.append_fill(op.reply.data(), op.reply.size());
            }
        });
        draining_ = nullptr;
        if (retired) c.release_receive_blocks();
        pass_answered(c, retired);
        wblat::retired(c);
        if (retired)
            c.set_last_interaction_s(*cached_now_s_);  // until now the client waited for us
        if (retired && TOMO_WB_POST_DRAIN(c)) plain_hold_fn_(retire_ctx_, c);
        bool did = retired != 0;
        did |= flush_deferred_oob(conn);
        if (conn.output_failed()) [[unlikely]]
            return stop_failed_output(conn, submit_allowed, retired);
        if ((track_output || (limit_refresh && output_limit_armed(c))) &&
            limit_fn_(limit_ctx_, c)) {
            if (submit_allowed) *submit_allowed = false;
            stats_.retired += retired;
            return true;
        }
        if (submit && !conn.nothing_to_write()) {
            if (epoll_)
                did |= pump<true>(c);
            else if (classify_cold_sends_)
                did |= pump<false, true>(c);
            else
                did |= pump<false>(c);
        }
        stats_.retired += retired;
        return did;
    }

    // The segment queue already knows its remaining byte count. Give its
    // existing vector builder a smaller window, without trimming afterwards.
    uint32_t send_window(Client& c, uint64_t left) {
        if (left <= turn_.bytes) [[likely]]
            return turn_.bytes;
        return again_ ? turn_.begin(c) : turn_.bytes;
    }

public:
    // Try to push whatever this client has buffered. Safe to call spuriously: if nothing is pending
    // or a send is already outstanding it does nothing. Returns true if a send was submitted.
    template <bool kEp = false, bool ClassifySend = false>
    bool pump(Client& c) {
        if (c.output_failed() || c.defer_output_send()) [[unlikely]]
            return false;
        if constexpr (kEp) {
            return pump_epoll(c);
        } else {
            if (c.send_inflight()) return false;  // preserve one-send-per-socket ordering

            Client& conn = c;
            // A legacy contiguous send may predate the first borrowed reply. It remains the wire head
            // until drained; the segment queue starts strictly after it.
            const size_t legacy_total = conn.send_buf().size();
            const size_t legacy_sent = conn.wsent();
            if (legacy_sent < legacy_total)
                return submit_legacy<kEp, ClassifySend>(c, legacy_total, legacy_sent);

            if (conn.has_pending_segments()) {
                bool has_borrow = false;
                uint32_t total = 0;
                const auto window = send_window(c, conn.segment_bytes());
                const uint32_t niov = conn.build_segment_iov(has_borrow, total, window);
                if (!niov) {
                    turn_.forget(c);
                    return false;
                }

                io_uring_sqe* s = ring_->sqe();
                if (!s) {
                    turn_.forget(c);
                    conn.release_send_iov();
                    return false;
                }
                io_uring_prep_sendmsg(s, conn.fd(), conn.send_msg(), MSG_NOSIGNAL);
                s->user_data = ur_tag(UrKind::Send, &c);
                ring_->note_send_pending<ClassifySend>();

                conn.set_segmented_send(true);
                conn.set_send_requested(total);
                conn.set_send_inflight(true);
                stats_.sends_submitted++;
                wblat::note_send(c);
                if (has_borrow) stats_.zc_sends++;
                return true;
            }

            // Nothing outstanding, so if the send buffer is fully written we may promote the fill
            // buffer. This is the ONLY point at which the two swap, and it is safe precisely because
            // send_inflight is false here.
            if (conn.write_drained() && conn.has_pending_fill()) conn.swap_buffers();

            const size_t total = conn.send_buf().size();
            const size_t sent = conn.wsent();
            return sent < total ? submit_legacy<kEp, ClassifySend>(c, total, sent) : false;
        }
    }

    // The epoll send loop uses the uring pump's source order: legacy remainder, segment queue,
    // then promoted fill buffer. A Borrow segment goes to the kernel by pointer through an
    // iovec and is released for the bytes the kernel reports accepted. Each write is issued
    // and accounted synchronously here.
    //
    // A cut successful write leaves the socket writable. No edge is
    // promised, so queue the rest on the IO owner's next serving pass.
    // Other exits: nothing left to write; EAGAIN (the socket is
    // full, so stop staged and let the EPOLLOUT edge call us back); or a fatal errno, which latches
    // send_failed_ for the io loop to turn into a close. An ordinary
    // short write loops from the updated frontier.
    bool pump_epoll(Client& c) {
        Client& conn = c;
        bool did = false;
        for (;;) {
            const size_t legacy_total = conn.send_buf().size();
            const size_t legacy_sent = conn.wsent();
            if (legacy_sent < legacy_total) {
                if (!write_legacy_epoll(c, legacy_total, legacy_sent, did)) return did;
                continue;
            }
            if (conn.has_pending_segments()) {
                bool has_borrow = false;
                uint32_t total = 0;
                const auto left = conn.segment_bytes();
                const bool cut = left > turn_.bytes && again_;
                const uint32_t niov =
                    conn.build_segment_iov(has_borrow, total, send_window(c, left));
                if (!niov) {
                    turn_.forget(c);
                    return did;
                }
                conn.set_segmented_send(true);
                conn.set_send_requested(total);
                stats_.sends_submitted++;
                wblat::note_send(c);
                if (has_borrow) stats_.zc_sends++;
                const ssize_t n = retry_interrupted([&] {
                    return ::sendmsg(conn.fd(), conn.send_msg(), MSG_NOSIGNAL | MSG_DONTWAIT);
                });
                // note_send_stop reads errno. Record it before returning storage.
                if (n <= 0)
                    note_send_stop(c, n);
                else if (cut)
                    turn_.finish(c, uint32_t(n));
                conn.release_send_iov();
                if (n <= 0) return did;
                stats_.zc_bytes += conn.consume_segments(
                    static_cast<uint32_t>(n),
                    [&](int32_t shard, const char* ptr) { release(shard, ptr); });
                stats_.bytes_sent += static_cast<uint64_t>(n);
                tls_signals_->net_output_bytes.store(
                    tls_signals_->net_output_bytes.load(std::memory_order_relaxed) +
                        static_cast<uint64_t>(n),
                    std::memory_order_relaxed);
                if (static_cast<uint32_t>(n) < total)
                    stats_.short_writes++;
                else
                    stats_.sends_completed++;
                c.set_last_interaction_s(*cached_now_s_);
                did = true;
                if (cut) {
                    again_(retire_ctx_, c);
                    return did;
                }
                continue;
            }
            if (conn.write_drained() && conn.has_pending_fill()) {
                conn.swap_buffers();
                continue;
            }
            return did;
        }
    }

    // Non-templated wrapper for the two cold sites that cannot carry the engine in their type:
    // close_client's TLS alert/close_notify drain, and the CLIENT REPLY suppressed serve.
    bool pump_tls_any(Client& c, TlsConn& tls) {
        if (epoll_) return pump_tls<true>(c, tls);
        return classify_cold_sends_ ? pump_tls<false, true>(c, tls) : pump_tls<false>(c, tls);
    }

    // Advance TLS output on the connection IO owner, or the joined shutdown coordinator,
    // with a bound engine and stable Client/TlsConn.
    // Send pending ciphertext first, then offer the plaintext head to OpenSSL. Client cursors advance
    // by accepted plaintext; BIO cursors advance by ciphertext send results. Borrow segments abort,
    // and WANT retries require the same pinned plaintext range. An in-flight send/SQE shortage or
    // WANT leaves work staged. True means ciphertext was submitted or OpenSSL accepted plaintext;
    // false also covers no pending output, an in-flight send, WANT, SQE shortage and TLS failure.
    // Callers check tls.failed() for TLS teardown, not this result. No cross-thread state is
    // published here beyond the submitted IO request.
    template <bool kEp = false, bool ClassifySend = false>
    bool pump_tls(Client& c, TlsConn& tls) {
        if (c.send_inflight() || c.output_failed()) return false;

        // Ciphertext already materialized by OpenSSL is always the wire head. Its CQE advances only
        // the external BIO cursor; it never advances Client's plaintext segment/wsent frontiers.
        const char* cipher = nullptr;
        const int cipher_bytes = tls.peek_output(cipher);
        if (cipher_bytes > 0)
            return submit_tls_cipher<kEp, ClassifySend>(c, tls, cipher,
                                                        static_cast<uint32_t>(cipher_bytes));
        if (!tls.connected() || c.defer_output_send()) return false;

        Client& conn = c;
        const char* plain = nullptr;
        size_t plain_bytes = 0;
        bool segmented = false;

        const size_t legacy_total = conn.send_buf().size();
        const size_t legacy_sent = conn.wsent();
        if (legacy_sent < legacy_total) {
            plain = conn.send_buf().data() + legacy_sent;
            plain_bytes = legacy_total - legacy_sent;
        } else if (conn.has_pending_segments()) {
            bool has_borrow = false;
            uint32_t total = 0;
            const uint32_t niov = conn.build_segment_iov(has_borrow, total);
            if (!niov) return false;
            // Both producers are gated before this point. Keep this defensive assertion close to
            // encryption: a future producer must not silently resurrect borrowed TLS output.
            if (has_borrow) std::abort();
            plain = static_cast<const char*>(conn.send_msg()->msg_iov[0].iov_base);
            plain_bytes = conn.send_msg()->msg_iov[0].iov_len;
            segmented = true;
        } else {
            if (conn.write_drained() && conn.has_pending_fill()) conn.swap_buffers();
            const size_t total = conn.send_buf().size();
            const size_t sent = conn.wsent();
            if (sent >= total) {
                // The last reply and all ciphertext have drained. A silent TLS peer
                // can still own a uring recv/poll; wake its CQE so the
                // safe_to_release fence can finish close-after-reply teardown.
                if constexpr (!kEp)
                    if (c.closing() && c.rob().quiesced() && c.recv_armed())
                        (void)::shutdown(c.fd(), SHUT_RDWR);
                return false;
            }
            plain = conn.send_buf().data() + sent;
            plain_bytes = total - sent;
        }

        // A lost transport takes no further reply. Only what the BIO already held (the alert or
        // close_notify of the close) went out above; encrypting more would feed a dead socket.
        if (c.transport_lost()) return false;

        if (tls.has_pinned_plain()) {
            const char* pinned = nullptr;
            size_t pinned_bytes = 0;
            tls.pinned_plain(pinned, pinned_bytes);
            // The retry contract is byte-identical. The client frontier cannot move on WANT_*.
            if (pinned != plain || pinned_bytes > plain_bytes) std::abort();
            plain = pinned;
            plain_bytes = pinned_bytes;
        }

        const TlsIoResult encrypted = tls.write_plain(plain, plain_bytes);
        if (encrypted.op == TlsOp::Progress) {
            const uint32_t plain_accepted = encrypted.bytes;
            if (tls.output_pending()) conn.hold_tls(plain_accepted);
            if (segmented) {
                (void)conn.consume_segments(
                    plain_accepted, [&](int32_t shard, const char* ptr) { release(shard, ptr); });
            } else {
                conn.commit_write(plain_accepted);
            }
            tls_signals_->tls_plaintext_output_bytes += plain_accepted;
            tls_signals_->net_output_bytes.store(
                tls_signals_->net_output_bytes.load(std::memory_order_relaxed) + plain_accepted,
                std::memory_order_relaxed);
            c.set_last_interaction_s(*cached_now_s_);
        } else if (encrypted.op == TlsOp::WantWrite) {
            tls_signals_->tls_want_write++;
        } else if (encrypted.op == TlsOp::WantRead) {
            tls_signals_->tls_want_read++;
        }
        if (tls.failed()) {
            if (!tls.last_error().empty())
                std::fprintf(stderr, "TLS client %llu: %s\n",
                             static_cast<unsigned long long>(c.id()), tls.last_error().c_str());
            return false;
        }

        cipher = nullptr;
        const int ready = tls.peek_output(cipher);
        if (ready > 0)
            return submit_tls_cipher<kEp, ClassifySend>(c, tls, cipher,
                                                        static_cast<uint32_t>(ready));
        return encrypted.op == TlsOp::Progress;
    }

    // Consume a send CQE on the IO owner or joined shutdown coordinator (with followup disabled),
    // releasing Client's send pin. The result is a byte count or negative errno.
    // Accepted bytes advance the legacy/segment frontier; completed borrows use release_fn_.
    // EAGAIN/EINTR retain output and optionally re-pump; fatal errors return false for teardown.
    // The Client and bound callbacks must survive this CQE; no reply is retired by this function.
    template <bool SubmitFollowup = true, bool ClassifySend = false>
    bool on_send_complete(Client& c, int res) {
        bool resubmit = false;
        {
            c.set_send_inflight(false);

            // Every submitted send has a positive length. Zero is terminal
            // and must not refresh the activity clock or resubmit the same bytes.
            if (res <= 0) {
                turn_.forget(c);
                if (retryable_socket_completion(res)) {
                    resubmit = true;
                } else if (res == -ECONNRESET || res == -EPIPE || res == -ECONNABORTED ||
                           c.closing()) {
                    // Peer resets/broken pipes/aborts and closing clients, including CLIENT KILL
                    // and kTLS on this path, are peer_aborts rather than send_errors: no reply
                    // the peer could still read is lost. Counting these as send_errors made
                    // send_errors == 0 assertions timing-dependent. The memory-BIO completion
                    // path makes the same split.
                    stats_.peer_aborts++;
                    return false;
                } else {
                    stats_.send_errors++;
                    return false;
                }
            } else {
                Client& conn = c;
                if (conn.segmented_send()) {
                    stats_.zc_bytes += conn.consume_segments(
                        static_cast<uint32_t>(res),
                        [&](int32_t shard, const char* ptr) { release(shard, ptr); });
                } else {
                    conn.commit_write(static_cast<uint32_t>(res));
                }
                stats_.bytes_sent += static_cast<uint64_t>(res);
                tls_signals_->net_output_bytes.store(
                    tls_signals_->net_output_bytes.load(std::memory_order_relaxed) +
                        static_cast<uint64_t>(res),
                    std::memory_order_relaxed);
                c.set_last_interaction_s(*cached_now_s_);
                if (static_cast<uint32_t>(res) < conn.send_requested()) stats_.short_writes++;
                const bool drained =
                    conn.segmented_send() ? !conn.has_pending_segments() : conn.write_drained();
                if (drained) {
                    stats_.sends_completed++;
                    // More replies may have accumulated in the fill buffer while this send was in
                    // flight; resubmit so they go out rather than waiting for an unrelated event.
                    if (conn.has_pending_fill() || conn.has_pending_segments()) resubmit = true;
                } else {
                    // A capped submission always leaves a suffix. The
                    // common drained completion never consults the clock.
                    turn_.finish(c, static_cast<uint32_t>(res));
                    // This includes a short write and a full kernel vector window with more queued
                    // segments. Both resume from the queue's (head index, byte offset) frontier.
                    resubmit = true;
                }
            }
        }
        if constexpr (SubmitFollowup)
            if (resubmit) pump<false, ClassifySend>(c);
        return true;
    }

    // Consume a ciphertext CQE on the IO owner, or joined shutdown coordinator with followup
    // disabled, while Client/TlsConn and callbacks are valid.
    // Clear the send pin and consume BIO bytes, never Client plaintext cursors. Retryable errors
    // optionally re-pump; failed BIO consumption/fatal sends return false, and the caller closes.
    // A connection whose transport is already lost discards the unsendable BIO output for
    // teardown; the caller owns the remaining lifetime fences.
    template <bool SubmitFollowup = true, bool ClassifySend = false>
    bool on_tls_send_complete(Client& c, TlsConn& tls, int res) {
        c.set_send_inflight(false);
        bool resubmit = false;
        // Every submitted send has a positive length: zero is as final as an error.
        if (res <= 0) {
            if (res < 0 && retryable_socket_completion(res)) {
                resubmit = true;
            } else if (c.transport_lost()) {
                // A rejected handshake or an abrupt peer can make the alert/close_notify flight
                // lose its race with socket teardown.  The connection is already doomed and no
                // application reply is being lost, so drop what the memory BIO holds instead of
                // reporting a false data-path send error or keeping close_client waiting on
                // unsendable bytes.
                discard_tls_output(c, tls);
                return true;
            } else {
                // The peer is gone, and so is every reply that the connection still owes, also
                // the replies of an orderly close (QUIT, a protocol error): the caller makes it a
                // lost one. Dropping the record here and going on sent the next record after it,
                // with the hold of this one still standing (an abort in Client::hold_tls).
                // Counted as on_send_complete counts.
                if (res == -ECONNRESET || res == -EPIPE || res == -ECONNABORTED || c.closing())
                    stats_.peer_aborts++;
                else
                    stats_.send_errors++;
                return false;
            }
        } else {
            const uint32_t cipher_sent = static_cast<uint32_t>(res);
            if (!tls.consume_output(cipher_sent)) {
                stats_.send_errors++;
                return false;
            }
            if (!tls.output_pending()) c.finish_tls();
            stats_.bytes_sent += cipher_sent;
            tls_signals_->tls_ciphertext_output_bytes += cipher_sent;
            c.set_last_interaction_s(*cached_now_s_);
            if (cipher_sent < c.send_requested())
                stats_.short_writes++;
            else
                stats_.sends_completed++;
            resubmit = true;
        }
        if constexpr (SubmitFollowup)
            if (resubmit) pump_tls<false, ClassifySend>(c, tls);
        return !tls.failed();
    }

    // Ciphertext that can no longer be sent leaves the memory BIO, and with it ends the hold on
    // the plaintext it carried (Client::hold_tls). The two belong together: whoever empties the
    // BIO without a send calls this.
    static void discard_tls_output(Client& c, TlsConn& tls) {
        const char* pending = nullptr;
        int bytes = 0;
        while ((bytes = tls.peek_output(pending)) > 0)
            if (!tls.consume_output(static_cast<uint32_t>(bytes))) break;
        c.finish_tls();
    }

    // A closed connection cannot send remaining segments. If a sendmsg is still in flight its
    // iovecs remain pinned until the CQE; otherwise every BORROW is returned immediately.
    void teardown(Client& c) {
        turn_.forget(c);
        if (const auto it = oob_defer_.find(&c); it != oob_defer_.end()) {
            for (auto& waiting : it->second.frames) waiting.frame.release(c);
            oob_defer_.erase(it);
        }
        if (c.send_inflight()) return;
        c.finish_tls();
        c.release_all_segments([&](int32_t shard, const char* ptr) { release(shard, ptr); });
    }

    // Migration must neither splice nor strand a push frame. Combined with Client's empty output
    // segments and no-send predicate, this also proves that no zero-copy value pointer remains in
    // the kernel on behalf of this connection.
    bool migration_ready(const Client& c) const {
        return draining_ != &c && oob_defer_.find(const_cast<Client*>(&c)) == oob_defer_.end();
    }

    // Dead clients still receive their send CQE during the deferred-free window. Consume whatever
    // reached the wire, then release both the completed and unsent BORROW segments exactly once.
    void on_dead_send_complete(Client& c, int res) {
        turn_.forget(c);
        c.set_send_inflight(false);
        if (res > 0) {
            if (c.segmented_send()) {
                stats_.zc_bytes += c.consume_segments(
                    static_cast<uint32_t>(res),
                    [&](int32_t shard, const char* ptr) { release(shard, ptr); });
            } else {
                c.commit_write(static_cast<uint32_t>(res));
            }
            stats_.bytes_sent += static_cast<uint64_t>(res);
            tls_signals_->net_output_bytes.store(
                tls_signals_->net_output_bytes.load(std::memory_order_relaxed) +
                    static_cast<uint64_t>(res),
                std::memory_order_relaxed);
        }
        teardown(c);
    }

    void on_dead_tls_send_complete(Client& c, TlsConn& tls, int res) {
        c.set_send_inflight(false);
        if (res > 0) {
            const uint32_t cipher_sent = static_cast<uint32_t>(res);
            if (tls.consume_output(cipher_sent)) {
                stats_.bytes_sent += cipher_sent;
                tls_signals_->tls_ciphertext_output_bytes += cipher_sent;
            }
        }
        teardown(c);
    }

    struct Stats {
        uint64_t sends_submitted = 0;
        uint64_t sends_completed = 0;
        uint64_t short_writes = 0;
        uint64_t send_errors = 0;
        uint64_t peer_aborts = 0;     // peer closed mid-send; expected under kill/disconnect
        uint64_t limit_checks = 0;    // owner-local debug surface: selected checked decisions
        uint64_t limit_bypasses = 0;  // owner-local debug surface: class decisions with no limit
        uint64_t serves = 0;
        uint64_t serves_empty = 0;  // serve() retired nothing: a wake with no head-ready
        uint64_t bytes_sent = 0;
        uint64_t retired = 0;      // ops retired from ROBs by this sender
        uint64_t direct = 0;       // replies formatted in place by the worker (c->buf trick)
        uint64_t zc_sends = 0;     // sendmsg submissions whose iovecs include a BORROW
        uint64_t zc_bytes = 0;     // borrowed value bytes reported complete by the kernel
        uint64_t zc_releases = 0;  // loans returned on retirement, completion or teardown
    };
    Stats& stats() { return stats_; }
    const Stats& stats() const { return stats_; }
    void note_zc_suppressed_tls() { tls_signals_->tls_zc_suppressed++; }

    // A suppressed or failed MGET returns its remaining loans directly at
    // retirement. Count those here too, before the same IO-to-owner handoff.
    void release(int32_t shard, const char* ptr) {
        stats_.zc_releases++;
        release_fn_(release_ctx_, shard, ptr);
    }

private:
    // A code precedes any following spill. Keep them separate so a
    // transferred payload never needs shifting to make room for the code.
    [[gnu::noinline]] static void stage_code_segment(Client& c, const Op& op) {
        char code[kReplyCodeMax];
        const auto n = format_reply_code(code, op.reply_code_, op.reply_ival_);
        c.append_buf_segment(code, n);
    }

    // Always run the retire hook first, even after an older reply failed. It settles committed
    // effects, notifications and scatter loans. A remaining value still belongs to this Op.
    bool discard_failed_reply(Client& c, Op& op) {
        if (op.reply.failed() || c.output_failed()) [[unlikely]] {
            c.fail_output();
            if (op.zc_ptr && op.zc_shard >= 0) release(op.zc_shard, op.zc_ptr);
            return true;
        }
        return false;
    }

    // A reply may already describe a committed write. Never substitute an error implying it
    // was refused. Fence the stream without another allocation and use the IO owner's normal
    // output-close callback only after drain published the new ROB frontier. Joined shutdown
    // has a no-op callback and owns the remaining cleanup itself.
    [[gnu::cold, gnu::noinline]] bool stop_failed_output(Client& c, bool* submit, uint32_t n) {
        if (submit) *submit = false;
        stats_.retired += n;
        limit_fn_(limit_ctx_, c);
        return true;
    }

    // Every earlier reply has been staged through this frontier. A command in which the client waits
    // (BLPOP, WAIT) does not hold a push back, also when it waits for minutes: it is the last one of
    // its connection, and no byte of its reply exists before it is done. Its slot stays Free until a
    // worker completes it.
    static uint64_t oob_frontier(Client& c) {
        const Rob<kRobWindow>& rob = c.rob();
        const uint64_t id = rob.flush_id();
        if (__builtin_expect(!c.blocked() || rob.in_flight() != 1, true)) return id;
        const auto state = rob.at(id).state.load(std::memory_order_acquire);
        return id + (state == OpState::Issued || state == OpState::Free);
    }

    // The map can contain frames for any connection served by this engine; an empty-map check
    // skips lookup when none are deferred. The drain has finished staging and release-published
    // its flush frontier, so eligible appends occur at frame boundaries.
    bool flush_deferred_oob(Client& conn) {
        if (__builtin_expect(oob_defer_.empty(), true)) return false;
        auto found = oob_defer_.find(&conn);
        if (found == oob_defer_.end()) return false;
        const uint64_t frontier = oob_frontier(conn);
        auto& queue = found->second.frames;
        bool flushed = false;
        while (!queue.empty() && queue.front().after <= frontier) {
            auto& frame = queue.front().frame;
            frame.release(conn);
            found->second.bytes -= frame.bytes.size();
            if (!conn.output_failed()) conn.append_oob(frame.bytes.data(), frame.bytes.size());
            queue.pop_front();
            flushed = true;
        }
        if (queue.empty()) oob_defer_.erase(found);
        return flushed;
    }

    // The send decision already fixed the cut. Keep its Done acquires
    // and the ROB's single retirement walk. While the existing fill tail
    // suffices there is no allocation, output debit or hook that can
    // change its backing store. Drop the cursor before the first exception.
    template <bool Coded, typename Retire>
    [[gnu::always_inline]] uint32_t drain_filled(Client& c, Retire&& retire) {
        auto& fill = c.fill_buf();
        char* next = fill.data() + fill.size();
        size_t room = c.output_failed() || c.has_pending_segments() ? 0 : fill.cap() - fill.size();
        return c.rob().drain([&](Op & op) __attribute__((always_inline)) {
            if (room && !op.zc_ptr && !op.output_account() && !op.reply.failed() &&
                op.reply.cap() <= Op::kShrinkKeep) {
                const auto n = op.reply.size();
                if constexpr (Coded) {
                    if (op.reply_code_) {
                        if (n || room < kReplyCodeMax) goto slow;
                        const auto len = format_reply_code(next, op.reply_code_, op.reply_ival_);
                        next += len;
                        room -= len;
                        fill.commit_raw(len);
                        return;
                    }
                }
                const size_t prefix = op.direct_len;
                if (prefix <= room && n <= room - prefix) {
                    if (prefix) ++stats_.direct;
                    if (n) std::memcpy(next + prefix, op.reply.data(), n);
                    next += n + prefix;
                    room -= n + prefix;
                    fill.commit_raw(n + prefix);
                    return;
                }
            }
        slow:
            room = 0;
            retire(op);
        });
    }

    // Coded is the loop's Fused template choice: flush_ready passes Fused to Phase2::serve.
    // run_fused (1s) instantiates Fused=true;
    // This avoids a runtime forwarding boundary that changes inlining of the retirement body.
    // The macro shares retirement, staging, OOB flushing, limits and accounting inside the original
    // template/lambda contexts; a separate function would change those compiler contexts. It adds
    // no runtime choice and preserves each specialization.
    // BeforeRetire, StageBorrow and the final pump are the only transport-specific statements.
    // Retire hooks materialize cross-shard state before examining the resulting borrow. Seal
    // A cold retire hook can run EXEC connection-local effects, including CONFIG SET.
    // Recheck class arming after such hooks even when this serve started unlimited.
    // older fill bytes before segments; direct bytes precede spills; coded replies render at
    // the fill frontier or materialize into the current segment.
#define TOMO_WB_SERVE_BODY(CopyRun, BeforeRetire, StageBorrow, ...)                   \
    stats_.serves++;                                                                  \
    Client& conn = c;                                                                 \
    if constexpr (TrackOutput)                                                        \
        preflight_output(conn);                                                       \
    else                                                                              \
        conn.stop_obuf_tracking();                                                    \
    bool limit_refresh = false;                                                       \
    draining_ = &c;                                                                   \
    auto retire = [&](Op& op) {                                                       \
        BeforeRetire if (op.zc_ptr) {                                                 \
            retire_fn_(retire_ctx_, conn, op);                                        \
            if constexpr (!TrackOutput) limit_refresh = true;                         \
        }                                                                             \
        op.finish_output();                                                           \
        if (discard_failed_reply(conn, op)) return;                                   \
        if (op.zc_ptr) {                                                              \
            conn.seal_fill_segment();                                                 \
            if constexpr (Coded)                                                      \
                if (op.reply_code_) stage_code_segment(conn, op);                     \
            conn.append_loan_header(op);                                              \
            StageBorrow if (op.direct_len) stats_.direct++;                           \
            return;                                                                   \
        }                                                                             \
        if (conn.has_pending_segments() || conn.transferable(op)) {                   \
            conn.seal_fill_segment();                                                 \
            if constexpr (Coded)                                                      \
                if (op.reply_code_) stage_code_segment(conn, op);                     \
            conn.append_reply_segment(op);                                            \
            if (op.direct_len) stats_.direct++;                                       \
        } else {                                                                      \
            if constexpr (Coded) {                                                    \
                if (op.reply_code_) {                                                 \
                    stage_coded_reply<TrackOutput>(conn, op);                         \
                    if (!op.reply.empty()) {                                          \
                        if constexpr (TrackOutput)                                    \
                            conn.append_fill(op.reply.data(), op.reply.size());       \
                        else                                                          \
                            conn.fill_buf().append(op.reply.data(), op.reply.size()); \
                    }                                                                 \
                    return;                                                           \
                }                                                                     \
            }                                                                         \
            if (op.direct_len) {                                                      \
                if constexpr (TrackOutput)                                            \
                    conn.commit_fill(op.direct_len);                                  \
                else                                                                  \
                    conn.fill_buf().commit_raw(op.direct_len);                        \
                stats_.direct++;                                                      \
            }                                                                         \
            if (!op.reply.empty()) {                                                  \
                if constexpr (TrackOutput)                                            \
                    conn.append_fill(op.reply.data(), op.reply.size());               \
                else                                                                  \
                    conn.fill_buf().append(op.reply.data(), op.reply.size());         \
            }                                                                         \
        }                                                                             \
    };                                                                                \
    const uint32_t retired = [&] {                                                    \
        if constexpr (CopyRun && !TrackOutput)                                        \
            return drain_filled<Coded>(c, retire);                                    \
        else                                                                          \
            return c.rob().drain(retire);                                             \
    }();                                                                              \
    draining_ = nullptr;                                                              \
    if (retired) c.release_receive_blocks();                                          \
    pass_answered(c, retired);                                                        \
    wblat::retired(c);                                                                \
    if (retired) c.set_last_interaction_s(*cached_now_s_);                            \
    if (retired && TOMO_WB_POST_DRAIN(c)) plain_hold_fn_(retire_ctx_, c);             \
    bool did = retired != 0;                                                          \
    did |= flush_deferred_oob(conn);                                                  \
    if (conn.output_failed()) [[unlikely]]                                            \
        return stop_failed_output(conn, submit_allowed, retired);                     \
    if (TrackOutput || (limit_refresh && output_limit_armed(c))) {                    \
        if (limit_fn_(limit_ctx_, c)) {                                               \
            if (submit_allowed) *submit_allowed = false;                              \
            stats_.retired += retired;                                                \
            if (!retired) stats_.serves_empty++;                                      \
            return true;                                                              \
        }                                                                             \
    }                                                                                 \
    if constexpr (Submit) __VA_ARGS__                                                 \
    stats_.retired += retired;                                                        \
    if (!retired) stats_.serves_empty++;                                              \
    return did;

    template <bool TlsNoBorrow, bool kEp, bool Submit, bool ClassifySend, bool Coded>
    [[gnu::cold]] [[gnu::noinline]]
    bool serve_output_limited(Client& c, bool* submit_allowed = nullptr) {
        return serve_impl<true, TlsNoBorrow, kEp, Submit, ClassifySend, Coded>(c, submit_allowed);
    }
    template <bool kEp, bool Submit, bool ClassifySend, bool Coded>
    [[gnu::cold]] [[gnu::noinline]]
    bool serve_tls_output_limited(Client& c, TlsConn& tls, bool* submit_allowed = nullptr) {
        return serve_tls_impl<true, kEp, Submit, ClassifySend, Coded>(c, tls, submit_allowed);
    }

    // Ordinary/kTLS retirement on the IO owner or joined shutdown coordinator: acquire Done
    // Ops through drain, run special-state hooks,
    // then stage bytes before borrows and CRLF. TrackOutput selects accounting/limit closure;
    // Submit=false leaves pumping to the caller and clears submit_allowed on a limit close.
    // TlsNoBorrow copies and releases values instead of lending them to the kernel. Bound callback
    // lifetimes and Client pins are required; pumping retains unsent work, allocations may throw.
    template <bool TrackOutput, bool TlsNoBorrow, bool kEp, bool Submit, bool ClassifySend,
              bool Coded>
    bool serve_impl(Client& c, bool* submit_allowed = nullptr) {
        TOMO_WB_SERVE_BODY(
            !TlsNoBorrow,
            if constexpr (TlsNoBorrow) {
                if (op.no_borrow()) note_zc_suppressed_tls();
            },
            if constexpr (TlsNoBorrow) {
                conn.append_buf_segment(op.zc_ptr, op.zc_len);
                release(op.zc_shard, op.zc_ptr);
                note_zc_suppressed_tls();
            } else if (!conn.append_borrow_segment(op.zc_ptr, op.zc_len, op.zc_shard)) {
                release(op.zc_shard, op.zc_ptr);
            } conn.append_loan_crlf();
            , if (!conn.nothing_to_write()) did |= pump<kEp, ClassifySend>(c);)
    }

    // Userspace-TLS retirement on the IO owner or joined shutdown coordinator; the Done-acquire,
    // callback and output-limit
    // contract as serve_impl. Copy borrowed values into owned segments and release the shard
    // references after staging CRLF. Submit also considers pending ciphertext; WANT/SQE shortage
    // leaves output for later progress. Client/TlsConn and bound callbacks must remain valid.
    template <bool TrackOutput, bool kEp, bool Submit, bool ClassifySend, bool Coded>
    bool serve_tls_impl(Client& c, TlsConn& tls, bool* submit_allowed = nullptr) {
        // Userspace TLS seals CRLF before release; kTLS above releases before CRLF.
        // Ciphertext can remain after all plaintext has drained. Submit=false skips this pump.
        TOMO_WB_SERVE_BODY(false, if (op.no_borrow()) note_zc_suppressed_tls();
                           , conn.append_buf_segment(op.zc_ptr, op.zc_len);
                           conn.append_static_segment(kCrlf, sizeof(kCrlf));
                           release(op.zc_shard, op.zc_ptr); note_zc_suppressed_tls();
                           , if (!conn.nothing_to_write() || tls.output_pending()) did |=
                             pump_tls<kEp, ClassifySend>(c, tls);)
    }
#undef TOMO_WB_SERVE_BODY
    template <bool kEp, bool ClassifySend = false>
    bool submit_legacy(Client& c, size_t total, size_t sent) {
        if constexpr (kEp) {
            bool did = false;
            (void)write_legacy_epoll(c, total, sent, did);
            return did;
        } else {
            io_uring_sqe* s = ring_->sqe();
            if (!s) return false;
            const size_t left = total - sent;
            const size_t request = left <= turn_.bytes ? left : send_window(c, left);
            io_uring_prep_send(s, c.fd(), c.send_buf().data() + sent, request, MSG_NOSIGNAL);
            s->user_data = ur_tag(UrKind::Send, &c);
            ring_->note_send_pending<ClassifySend>();

            c.set_segmented_send(false);
            c.set_send_requested(static_cast<uint32_t>(request));
            c.set_send_inflight(true);
            stats_.sends_submitted++;
            wblat::note_send(c);
            return true;
        }
    }

    // One legacy-buffer write. `did` is only raised when bytes actually moved; the bool return says
    // "keep going" so the caller's loop can distinguish a short write (retry) from a stop.
    bool write_legacy_epoll(Client& c, size_t total, size_t sent, bool& did) {
        const size_t left = total - sent;
        const bool cut = left > turn_.bytes && again_;
        const size_t request = left <= turn_.bytes ? left : send_window(c, left);
        c.set_segmented_send(false);
        c.set_send_requested(static_cast<uint32_t>(request));
        stats_.sends_submitted++;
        wblat::note_send(c);
        const ssize_t n = retry_interrupted([&] {
            return ::send(c.fd(), c.send_buf().data() + sent, request, MSG_NOSIGNAL | MSG_DONTWAIT);
        });
        if (n <= 0) {
            note_send_stop(c, n);
            return false;
        }
        if (cut) turn_.finish(c, uint32_t(n));
        c.commit_write(static_cast<uint32_t>(n));
        stats_.bytes_sent += static_cast<uint64_t>(n);
        tls_signals_->net_output_bytes.store(
            tls_signals_->net_output_bytes.load(std::memory_order_relaxed) +
                static_cast<uint64_t>(n),
            std::memory_order_relaxed);
        if (static_cast<size_t>(n) < request)
            stats_.short_writes++;
        else if (c.write_drained())
            stats_.sends_completed++;
        c.set_last_interaction_s(*cached_now_s_);
        did = true;
        if (cut) {
            again_(retire_ctx_, c);
            return false;
        }
        return true;
    }
    // Every offer is nonempty. Zero gives neither progress nor a promise of
    // another EPOLLOUT edge. Report failure without consulting stale errno.
    void note_send_stop(Client& c, ssize_t n) {
        const int err = n == 0 ? EIO : errno;
        turn_.forget(c);
        if (err == EAGAIN || err == EWOULDBLOCK) return;
        if (err == ECONNRESET || err == EPIPE || err == ECONNABORTED || c.closing())
            stats_.peer_aborts++;
        else
            stats_.send_errors++;
        send_failed_ = true;
    }

    template <bool kEp, bool ClassifySend = false>
    bool submit_tls_cipher(Client& c, TlsConn& tls, const char* cipher, uint32_t bytes) {
        if constexpr (kEp) {
            // Drain every record OpenSSL has already produced in one call. Recursing back through
            // pump_tls would re-enter the plaintext half and could hand SSL_write a moved frontier.
            bool did = false;
            const char* pending = cipher;
            uint32_t remaining = bytes;
            while (remaining) {
                c.set_send_requested(remaining);
                stats_.sends_submitted++;
                wblat::note_send(c);
                const ssize_t n = retry_interrupted([&] {
                    return ::send(c.fd(), pending, remaining, MSG_NOSIGNAL | MSG_DONTWAIT);
                });
                if (n <= 0) {
                    note_send_stop(c, n);
                    return did;
                }
                const uint32_t sent = static_cast<uint32_t>(n);
                if (!tls.consume_output(sent)) {
                    send_failed_ = true;
                    return did;
                }
                if (!tls.output_pending()) c.finish_tls();
                stats_.bytes_sent += sent;
                tls_signals_->tls_ciphertext_output_bytes += sent;
                c.set_last_interaction_s(*cached_now_s_);
                did = true;
                if (sent < remaining)
                    stats_.short_writes++;
                else
                    stats_.sends_completed++;
                // consume_output moved the BIO frontier, so re-peek rather than advancing `pending`
                // ourselves: the next record may live in a different block of the memory BIO.
                pending = nullptr;
                const int ready = tls.peek_output(pending);
                remaining = ready > 0 ? static_cast<uint32_t>(ready) : 0;
            }
            return did;
        } else {
            io_uring_sqe* s = ring_->sqe();
            if (!s) return false;
            io_uring_prep_send(s, c.fd(), cipher, bytes, MSG_NOSIGNAL);
            s->user_data = ur_tag(UrKind::TlsSend, &c);
            ring_->note_send_pending<ClassifySend>();
            c.set_send_requested(bytes);
            c.set_send_inflight(true);
            stats_.sends_submitted++;
            wblat::note_send(c);
            return true;
        }
    }

    inline static constexpr char kCrlf[2] = {'\r', '\n'};
    Ring* ring_ = nullptr;
    PlainHoldFn again_ = nullptr;
    SendTurn turn_;
    void* release_ctx_ = nullptr;
    ReleaseFn release_fn_ = nullptr;
    void* retire_ctx_ = nullptr;
    RetireFn retire_fn_ = nullptr;
    PlainHoldFn plain_hold_fn_ = nullptr;
    const std::atomic<uint8_t>* limit_armed_ = nullptr;
    void* limit_ctx_ = nullptr;
    LimitFn limit_fn_ = nullptr;
    void (*refresh_limit_)(void*, Client&) = nullptr;
    const uint32_t* cached_now_s_ = nullptr;
    LoopSignals* tls_signals_ = nullptr;
    // Engine, for the cold non-templated entry points only. The hot send path never reads it.
    bool epoll_ = false;
    bool send_failed_ = false;
    bool classify_cold_sends_ = false;
    // The connection whose retire drain is running right now, or null. defer_oob() uses it to make
    // parking unconditional across the partial-reply staging window.
    const Client* draining_ = nullptr;
    std::unordered_map<Client*, DeferredOobQueue> oob_defer_;
    Stats stats_;
};

}  // namespace tomo
