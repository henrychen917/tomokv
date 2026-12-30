// IO-owned reply selection and bounded ready-client service.
#pragma once
#include <string>
#include <type_traits>
#include "../net/conn.h"
#include "wblat.h"

namespace tomo::wb_rule {
enum class Reason : uint8_t { Complete, Half, Units, Large, Single, Deferred, Other, Held, Count };

// Use IO-owned sizes, excluding submitted send/segment bytes from the next batch.
// buffered_output_bytes walks the segment queue without a byte counter or allocation. At a
// valid writeback frontier its send remainder is send_buf().size()-wsent().
template <class Connection>
inline size_t staged_bytes(Connection& c) {
    return c.send_inflight() ? c.fill_buf().size() : c.buffered_output_bytes();
}

template <class Operation>
inline size_t code_bytes(const Operation& op) {
    switch (static_cast<ReplyCode>(op.reply_code_)) {
        case ReplyCode::Ok:
        case ReplyCode::Nil:
        case ReplyCode::NullArray:
            return 5;
        case ReplyCode::Pong:
            return 7;
        case ReplyCode::EmptyStr:
            return 6;
        case ReplyCode::NullResp3:
            return 3;
        case ReplyCode::True:
        case ReplyCode::False:
            return 4;
        case ReplyCode::Int: {
            int64_t v = op.reply_ival_;
            size_t n = 4;  // colon, one digit, CRLF
            if (v < 0) {
                ++n;
                v = -v;
            }
            while (v >= 10) {
                v /= 10;
                ++n;
            }
            return n;
        }
        default:
            return 0;
    }
}

template <class Operation>
inline size_t reply_bytes(const Operation& op) {
    // Caller has acquired Done. Never read reply lengths from an executing op.
    // Negative zc_shard encodes a retire hook/state, not a borrowed value. Its
    // eventual output is unknown here: do not count zc_len as payload in that case.
    return op.reply.size() + (op.reply_code_ ? code_bytes(op) : op.direct_len) +
           (op.zc_ptr && op.zc_shard >= 0 ? size_t(op.zc_len) + 2 : 0);
}
inline bool defer(Client& c, Reason* reason = nullptr) {
    c.wb_wait_clear();
    const auto decision = wblat::decide(c, staged_bytes(c));
    const bool hold = decision == wblat::Decision::Empty || decision == wblat::Decision::Hold;
    if (reason)
        *reason = hold                                    ? Reason::Deferred
                  : decision == wblat::Decision::Complete ? Reason::Complete
                  : decision == wblat::Decision::Single   ? Reason::Single
                                                          : Reason::Other;
    return hold;
}
// Both modes use the same acquire walk and FIFO lifetime rule. Coded preserves
// the caller's encoder capability; it is not a policy selector.
struct Phase2 {
    // Contract: The owning IoLoop calls serve from its FIFO in
    // split/fused mode. Capture the current ready-list size as the visit budget. defer acquires
    // Done before reading replies; deferred clients keep their pin and closing clients keep
    // draining. A dead client is skipped after removing the FIFO pin. TLS/epoll failures use
    // the IO close paths; return value counts work/served clients rather than guaranteeing a
    // successful socket send.
    template <bool HasTls, bool kEp, class Loop, bool Coded = true, bool Strict = false>
    __attribute__((always_inline)) static inline uint32_t serve(Loop& loop) {
        using ServerType = std::remove_pointer_t<decltype(loop.srv_)>;
        uint32_t work = 0;
        uint32_t served = 0;
        bool urgent = false;
        // Recompute over this captured FIFO, including the pre-park sweep. A
        // completed, served or dead connection must not leave a stale deadline.
        if (wblat::local) {
            // Event-driven callers poll BEFORE their AOF fence, so a busy-owner
            // or lost-notice event cannot populate this FIFO after the fence.
            if constexpr (!requires { loop.wb_group_poll(); }) {
                wblat::local->held_replies = 0;
                if constexpr (requires { loop.wb_group_routes(); }) loop.wb_group_routes();
                wblat::local->snapshot_busy();
            }
        }
        const size_t ready_now = loop.pending_serve_.size();
        const size_t serve_budget = ready_now;
        size_t visits = 0;
        while (served < serve_budget && visits < ready_now && !loop.pending_serve_.empty()) {
            Client* c = loop.pending_serve_.front();
            // Three ahead: the time of a line from the farthest core.
            if (loop.pending_serve_.size() > 3) loop.pending_serve_[3]->rob().warm_reply();
            loop.pending_serve_.pop_front();
            ++visits;
            if constexpr (requires { loop.wb_group_begin(*c); }) loop.wb_group_begin(*c);
            const bool previous = c->wb_wait_active();
            // Freeze the acquired Done prefix before WB can observe additional completions.
            // Only the strict instantiation samples the visibility frontier.
            uint64_t strict_limit = 0;
            if constexpr (Strict) {
                if (!c->dead()) {
                    strict_limit = loop.strict_retire_limit(*c);
                    if (strict_limit == c->rob().flush_id() && !c->rob().quiesced() &&
                        !staged_bytes(*c) &&
                        c->rob().at(strict_limit).state.load(std::memory_order_acquire) ==
                            OpState::Done) {
                        if constexpr (requires { loop.wb_group_release(*c, previous); })
                            if (previous) loop.wb_group_release(*c, true);
                        loop.wb_group_end(*c);
                        if constexpr (requires { loop.observe_held_output(c); })
                            loop.observe_held_output(c);
                        loop.pending_serve_.push_back(
                            c);  // keep FIFO lifetime pin, never go dormant
#if !TOMO_STRICT_BUILD
                        ++work;  // v1 default body retained for binary identity
#endif
                        continue;
                    }
                }
            }
            Reason reason = Reason::Other;
            bool room = false;
            const bool held = !c->dead() && defer(*c, &reason);
            if constexpr (requires { loop.wb_room_hold(*c, previous); }) {
                if (previous || c->capacity_wait()) {
                    room = !c->dead() && !held &&
                           (!Strict || strict_limit == c->rob().dispatch_id()) &&
                           loop.wb_room_hold(*c, previous);
                    if (!room)
                        loop.wb_group_release(*c, previous);
                    else
                        reason = Reason::Held;
                }
            }
            if constexpr (requires { loop.wb_group_end(*c); }) loop.wb_group_end(*c);
            if (!c->dead()) {
                if constexpr (requires { loop.wb_note_reason(reason); })
                    loop.wb_note_reason(reason);
            }
            if constexpr (requires { loop.observe_held_output(c); })
                if (held || room) loop.observe_held_output(c);
            if (room) {
                if (!c->output_failed()) {
                    // Still FIFO-pinned, including when no more completion
                    // notices are due. The idle path wakes for the earliest subscription.
                    loop.pending_serve_.push_back(c);
                    continue;
                }
                if constexpr (requires { loop.wb_group_release(*c, previous); })
                    loop.wb_group_release(*c, true);
            }
            if (held && !c->output_failed()) {
                // Nothing to send, or a batch that is about to be whole. A completion, a long
                // command on a worker it waits for, new input or staged output repins the
                // client on the ready FIFO.
                // The notice of a read that has paused with its data brings the connection here
                // too: it may give back the read point it holds for that read.
                if constexpr (requires { loop.settle_read_point(*c); })
                    if (__builtin_expect(c->paused_reads().load(std::memory_order_relaxed) != 0,
                                         false))
                        loop.settle_read_point(*c);
                if constexpr (requires { loop.wb_group_hold(*c); }) {
                    loop.wb_group_hold(*c);
                    continue;
                }
                loop.pending_serve_.push_back(c);
                continue;
            }
            c->wb_wait_clear();  // served or dead: leaving the FIFO
            c->set_serve_pending(false);
            // Closing conns MUST still be served -- their ROB has to drain before quiesce can let
            // loop.close_client finish. Only corpses (freed-pending) are skippable.
            if (c->dead()) continue;
            urgent |= previous || wblat::partial_reason != 0;
            served++;
            wblat::SendScope wb_group_cut(*c, true);
            [[maybe_unused]] auto visibility_cut = [&] {
                if constexpr (Strict) {
                    struct Scope {
                        RobDrainCut saved;
                        Scope(Client& client, uint64_t limit) : saved(rob_drain_cut) {
                            if (saved.rob == &client.rob()) limit = std::min(limit, saved.end);
                            rob_drain_cut = {&client.rob(), limit};
                        }
                        ~Scope() { rob_drain_cut = saved; }
                    };
                    return Scope(*c, strict_limit);
                } else
                    return 0;
            }();
            // Strict prefix cuts, like unfinished groups, must stay reachable
            // in every policy even when their Done notices
            // were consumed before this bounded drain. This scope also covers
            // suppressed replies and transport-specific early exits.
            struct GroupPending {
                Loop& loop;
                Client* client;
                ~GroupPending() {
                    if (!client->dead() && !client->rob().quiesced() && !client->serve_pending()) {
                        client->set_serve_pending(true);
                        loop.pending_serve_.push_back(client);
                    }
                }
            } group_pending{loop, c};
            // CLIENT REPLY OFF/SKIP. ONE predicted-false test per SERVED CONNECTION -- not per
            // operation: a p32 batch amortises it over 32 replies. The suppressed drain lives in
            // the cold object and discards bytes instead of staging them.
            if (__builtin_expect((loop.climon_armed_cached_ &
                                  (ServerType::kClimonReply | ServerType::kClimonTracking)) != 0,
                                 false) &&
                loop.climon_reply_suppressed(c)) {
                work += loop.climon_serve_suppressed(c);
                if constexpr (kEp)
                    if (loop.wb_.take_send_failure()) loop.epoll_close_now(c);
                continue;
            }
            if constexpr (HasTls) {
                if (auto* tls = loop.tls_engine(c)) {
                    if (loop.wb_.template serve_tls<kEp, false, Coded>(*c, *tls)) work++;
                    if (c->dead()) continue;  // the close callback released the TLS slot
                    if (tls->socket_userspace() && tls->has_pinned_plain())
                        loop.template arm_tls_socket_poll<kEp>(c, tls->wanted());
                    if (tls->failed())
                        loop.close_client(c, tls->output_pending() || c->send_inflight());
                } else if (auto* slot = loop.tls_slot_conn(c); slot && slot->ktls()) {
                    if (loop.wb_.template serve_ktls<kEp, false, Coded>(*c)) work++;
                } else if (loop.wb_.template serve<kEp, false, Coded>(*c)) {
                    work++;
                }
            } else if (loop.wb_.template serve<kEp, false, Coded>(*c)) {
                work++;
            }
            c->restart_slots();
            // A synchronous send has no CQE to report a fatal errno through, so the engine latches
            // it and the decision to tear the connection down is taken here instead. Consuming it
            // per served connection is deliberate: a bit left set would close the NEXT one.
            if constexpr (kEp)
                if (loop.wb_.take_send_failure()) loop.epoll_close_now(c);
        }
        work += served;
        if constexpr (!kEp && requires { loop.wb_submit_prefix(); })
            if (urgent) loop.wb_submit_prefix();
        return work;
    }
};
}  // namespace tomo::wb_rule
