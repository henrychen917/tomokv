// IO-owned writeback eligibility and bounded ready-client service, included by io_loop.h and
// configuration. Both thread modes use small-pipeline completion, byte threshold or half-prefix
// eligibility. Reply sizing acquires each Done state; retirement/encoding remain in writeback.
// Deferred clients retain their FIFO lifetime pin, and closing clients still drain their ROB.

#pragma once
#include <cstdio>
#include <ratio>
#include <string>
#include <type_traits>
#include "../net/conn.h"

#ifdef TOMO_EXEC1S_WB
namespace tomo {
bool multi_wb_prefix_hold(Client&);
}
#endif
namespace tomo::wb_rule {
// Small-pipeline cutoff; this policy constant is independent of batch and reply sizes. Its
// selection evidence is recorded in docs/decisions/readability-a7.md.
inline constexpr unsigned /* TOMO_TOOL_BIND kSmallPipe */ kSmallPipe = 16;
// Maximum counted visits before a small pipeline falls back to the half-prefix rule. Its
// selection evidence is recorded in docs/decisions/readability-a7.md.
inline constexpr unsigned /* TOMO_TOOL_BIND kCompleteVisits */ kCompleteVisits = 3;
// Copied into IoLoop padding during init; no allocation or per-visit configuration lookup.
struct Settings {
    uint8_t policy = 1;
    uint8_t small_pipe = kSmallPipe;
    uint8_t complete_visits = kCompleteVisits;
};
// Preserve the measured eight-small-reply admission point at larger value sizes.
inline constexpr size_t kWbReplyUnit = 71;
// Independent early-service escape, including borrowed output; not a buffer limit.
inline constexpr size_t kWbLargeBytes = 16384;
enum class Reason : uint8_t { Complete, Half, Units, Large, Single, Deferred, Other, Held, Count };
// Split IO uses two learned completion intervals as its busy grace window. This is a
// dimensionless policy constant; there is no runtime knob or fixed machine-time bound.
inline constexpr uint64_t kIdleMultiplier = 2;

// Learn completion intervals only within a busy split-IO tenure. A completion
// after a park must not teach the duration of the long operation we waited for.
// Stack-local, using the pass clock cut: no allocation or extra clock read.
// Contract: The split IO loop owns this stack state. Its pass clock supplies now, with
// monotonic timestamps required by unsigned subtraction. park breaks completion-interval
// learning; a later completion cannot teach the duration of the blocked wait. No allocation,
// publication or waiting occurs here; active reports whether the caller should continue its
// busy grace period.
struct IdleWindow {
    uint64_t completion = 0, interval = 0, previous_pass = 0;
    bool waited = true;
    void observe(uint64_t now, bool advanced) {
        if (advanced) {
            if (!waited && completion) interval = std::max(interval, now - completion);
            if (!waited && previous_pass) interval = std::max(interval, now - previous_pass);
            completion = now;
            waited = false;
        }
        previous_pass = now;
    }
    bool active(uint64_t now) const {
        // Division defines the inclusive grace boundary without multiplication overflow.
        return !waited && completion && (now - completion) / kIdleMultiplier <= interval;
    }
    void park() { waited = true; }
};
// Dimensionless fraction of the in-flight ROB required as a contiguous Done prefix when the
// complete-prefix rule does not apply: immediately above small_pipe, or after complete_visits
// counted deferrals for small pipelines. complete_visits == 0 keeps the complete-prefix rule
// for small pipelines without counting. Reaching kWbufInline capped reply units or kWbLargeBytes raw bytes also permits
// service. Settings default to kSmallPipe and kCompleteVisits.
inline constexpr std::ratio<1, 2> kPolicyFraction{};

// Cold artifact selector: only the default 0/1 policy, no detector/probe bits.
// tools/archive/tools/wbland_artifacts.py patches this immediate for the frozen pol0 arm.
__attribute__((noinline, noclone)) inline int default_policy() {
    int policy;
    asm volatile("mov $1, %0" : "=a"(policy));
    return policy;
}

inline void info(std::string& body, int policy, unsigned small_pipe, unsigned complete_visits) {
    char line[128];
    std::snprintf(line, sizeof line,
                  "# Writeback\r\nwb_policy:%d\r\nwb_small_pipe:%u\r\nwb_complete_visits:%u\r\n",
                  policy, small_pipe, complete_visits);
    body += line;
}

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

template <class Connection>
inline bool defer(Connection& c, const Settings& cfg, Reason* reason = nullptr) {
    auto verdict = [reason](Reason why, bool hold = false) {
        if (reason) *reason = why;
        return hold;
    };
    int policy = cfg.policy;
    if (policy == 0) return verdict(Reason::Other);  // LATENCY: every ready head on every captured pass
    auto& rob = c.rob();
    const unsigned n = rob.in_flight();
    if (n <= 1) return verdict(Reason::Single);  // staged-only, pubsub, and p1 use ordinary serve
    size_t bytes = staged_bytes(c);
#ifdef TOMO_EXEC1S_WB
    // Already staged bytes may belong to an earlier ordinary command.
    if (!bytes && multi_wb_prefix_hold(c)) return verdict(Reason::Deferred, true);
#endif
    if (bytes >= kWbufInline) return verdict(Reason::Units);
    size_t units = bytes;
    const auto head = rob.flush_id();
    const unsigned small_pipe = cfg.small_pipe, complete_visits = cfg.complete_visits;
    // Keep this per-visit predicate off the encoder's register set. A live
    // register here spills once per integer reply; one stack byte keeps all
    // additional work at the visit boundary (locked by code-costs receipts).
    // D=0 completes without counting. Only the bounded predicate survives the
    // walk, so neither knob needs a live register through integer reply sizing.
    const volatile bool complete = n <= small_pipe && c.wb_deferrals() < complete_visits;
    const unsigned threshold =
        (complete || (complete_visits == 0 && n <= small_pipe))
            ? n
            : (n * kPolicyFraction.num + kPolicyFraction.den - 1) / kPolicyFraction.den;
    unsigned prefix = 0;
    // Both counters belong to IO, but Done can have holes. Neither head/tail nor
    // the threshold slot alone proves a contiguous prefix. At most ROB slots,
    // with early exit once either threshold is satisfied; retirement stays in WB.
    while (prefix < threshold) {
        const auto& op = rob.at(head + prefix);
        if (op.state.load(std::memory_order_acquire) != OpState::Done) break;
        // Reply assembly remains in writeback, in ROB order.
        // A Done scatter's byte size is unknown here; do not traverse its sub-ops.
        if (op.zc_ptr && op.zc_shard == Op::kScatterStateMarker) return verdict(Reason::Other);
        const size_t raw = reply_bytes(op);
        units += std::min(raw, kWbReplyUnit);
        bytes += raw;
        if (units >= kWbufInline) return verdict(Reason::Units);
        if (bytes >= kWbLargeBytes) return verdict(Reason::Large);
        ++prefix;
    }
    if (prefix >= threshold) return verdict(threshold == n ? Reason::Complete : Reason::Half);
    // One byte update per deferred visit, never per operation. The predicate
    // caps the count at D: half-rule and unbounded deferrals add zero, never wrap.
    c.wb_deferrals() += complete;
    return verdict(Reason::Deferred, true);
}
template <class Connection>
inline bool defer(Connection& c, int policy = 1, unsigned small_pipe = kSmallPipe,
                  unsigned complete_visits = kCompleteVisits) {
    const Settings cfg{static_cast<uint8_t>(policy), static_cast<uint8_t>(small_pipe),
                       static_cast<uint8_t>(complete_visits)};
    return defer(c, cfg);
}
// Both modes use the same acquire walk and FIFO lifetime rule. Coded preserves
// the caller's encoder capability; it is not a policy selector.
struct HeldPhase2;  // Generated armed envelope; ordinary Phase2 remains unchanged.
struct Phase2 {
    // Contract: The owning IoLoop calls serve from its FIFO or generated R7 sweep in
    // split/fused mode. Capture the current ready-list size as the visit budget. defer acquires
    // Done before reading replies; deferred clients keep their pin and closing clients keep
    // draining. A dead client is skipped after removing the FIFO pin. TLS/epoll failures use
    // the IO close paths; return value counts work/served clients rather than guaranteeing a
    // successful socket send.
    template <bool HasTls, bool kEp, class Loop, bool Coded = true>
    __attribute__((always_inline)) static inline uint32_t serve(Loop& loop) {
        using ServerType = std::remove_pointer_t<decltype(loop.srv_)>;
        uint32_t work = 0;
        uint32_t served = 0;
        const size_t ready_now = loop.pending_serve_.size();
        const size_t serve_budget = ready_now;
        size_t visits = 0;
        while (served < serve_budget && visits < ready_now && !loop.pending_serve_.empty()) {
            Client* c = loop.pending_serve_.front();
            loop.pending_serve_.pop_front();
            ++visits;
            const uint8_t previous_deferrals = c->wb_deferrals();
            Reason reason = Reason::Other;
            const bool held = !c->dead() && defer(*c, loop.wb_config_, &reason);
            if (!c->dead()) {
                if constexpr (requires { loop.wb_note_reason(reason); }) loop.wb_note_reason(reason);
            }
            if (held) {
                // Only advancing the bounded completion counter requires an
                // immediate next visit. Split IO supplies its learned grace.
                work += c->wb_deferrals() != previous_deferrals;
                // Keep the lifetime pin; a younger eligible connection may pass this head.
                loop.pending_serve_.push_back(c);
                continue;
            }
            c->wb_deferrals() = 0;  // served or dead: leaving the FIFO
            c->set_serve_pending(false);
            // Closing conns MUST still be served -- their ROB has to drain before quiesce can let
            // loop.close_client finish. Only corpses (freed-pending) are skippable.
            if (c->dead()) continue;
            served++;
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
            // A synchronous send has no CQE to report a fatal errno through, so the engine latches
            // it and the decision to tear the connection down is taken here instead. Consuming it
            // per served connection is deliberate: a bit left set would close the NEXT one.
            if constexpr (kEp)
                if (loop.wb_.take_send_failure()) loop.epoll_close_now(c);
        }
        work += served;
        return work;
    }
};
}  // namespace tomo::wb_rule
