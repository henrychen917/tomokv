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
#include "wblat.h"

#ifdef TOMO_EXEC1S_WB
namespace tomo {
bool multi_wb_prefix_hold(Client&);
}
#endif
namespace tomo::wb_rule {
// Whole-pipeline completion applies through the entire ROB window by default.
inline constexpr unsigned /* TOMO_TOOL_BIND kSmallPipe */ kSmallPipe = kRobWindow;
// Retained only as the legacy configuration default; visits no longer measure the wait.
inline constexpr unsigned /* TOMO_TOOL_BIND kCompleteVisits */ kCompleteVisits = 3;
// Copied into IoLoop during init; no allocation or per-visit configuration lookup.
struct Settings {
    uint8_t policy = 1;
    uint8_t small_pipe = kSmallPipe;
    int32_t complete_wait_us = -1;  // -1 auto, 0 unbounded, positive microseconds
};
// Preserve the measured eight-small-reply admission point at larger value sizes.
inline constexpr size_t kWbReplyUnit = 71;
// Independent early-service escape, including borrowed output; not a buffer limit.
inline constexpr size_t kWbLargeBytes = 16384;
enum class Reason : uint8_t { Complete, Half, Units, Large, Single, Deferred, Other, Held, Count };
// Auto estimates dispatch-to-first-observed-Done latency of short ordinary
// owner operations. Time decay (not sample-count decay) keeps saturation from
// erasing the high-water mark. Start at the cap so cold pipelines can merge.
inline constexpr uint64_t kCompleteWaitFloorUs = 1'000;
inline constexpr uint64_t kCompleteWaitCapUs = 4'000;
inline constexpr uint64_t kLatencyMultiplier = 4;
struct LatencyWindow {
    uint64_t peak_us = kCompleteWaitCapUs / kLatencyMultiplier;
    uint64_t decay_us = 0;
    void observe(uint64_t now_us, uint64_t age_us) {
        // Do not teach a debug-held/blocked operation or an arbitrarily late walk.
        if (age_us > kCompleteWaitCapUs) return;
        if (!decay_us) decay_us = now_us;
        if (now_us - decay_us >= 10'000) {
            peak_us -= (peak_us + 7) / 8;
            decay_us = now_us;
        }
        peak_us = std::max(peak_us, std::min(age_us, kCompleteWaitCapUs / kLatencyMultiplier));
    }
    uint16_t bound_us() const {
        return std::clamp(peak_us * kLatencyMultiplier, kCompleteWaitFloorUs, kCompleteWaitCapUs);
    }
};
struct PassClock {
    uint64_t now_us = 1;
    uint16_t auto_wait_us = kCompleteWaitCapUs;
    bool completed = false;
    // The auto cap fits in 16 bits, leaving room for this IO-private minimum
    // without growing PassClock. UINT32_MAX means no complete-wait deadline.
    mutable uint32_t park_wait_us = UINT32_MAX;
    LatencyWindow* latency = nullptr;  // IO-private, absent for fixed/unbounded modes
    void defer_for(uint32_t remaining_us) const {
        park_wait_us = std::min(park_wait_us, remaining_us);
    }
    unsigned park_timeout_ms(unsigned ceiling, uint64_t elapsed_us = 0) const {
        if (park_wait_us == UINT32_MAX) return ceiling;
        // The cold idle-timeout path already reads the clock. Discount work
        // since the pass cut so parking does not restart the remaining budget.
        if (elapsed_us > park_wait_us) return 0;
        const uint64_t remaining_us = std::max<uint64_t>(park_wait_us - elapsed_us, 1);
        // Both transport wait APIs accept whole milliseconds; never round down.
        // Equality still defers for a positive timeout instead of busy-spinning.
        return std::min<uint64_t>(ceiling, (remaining_us + 999) / 1000);
    }
};
static_assert(kCompleteWaitCapUs <= UINT16_MAX);
static_assert(sizeof(PassClock) == 24);  // preserve IoLoop's existing footprint
inline uint64_t wait_us(const Settings& cfg, const PassClock& clock) {
    return cfg.complete_wait_us < 0
        ? std::clamp<uint64_t>(clock.auto_wait_us, kCompleteWaitFloorUs, kCompleteWaitCapUs)
        : uint64_t(cfg.complete_wait_us);
}
// Idle grace remains separate from the operation-age bound.
inline constexpr uint64_t kIdleMultiplier = 2;
// Learn completion intervals only within a busy IO tenure. A completion
// after a park must not teach the duration of the long operation we waited for.
// Stack-local, using the pass clock cut: no allocation or extra clock read.
// Contract: The IO loop owns this stack state. Its pass clock supplies now, with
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
// After the time bound (or above small_pipe), require a contiguous half prefix.
// Only that fallback admits the capped-unit escape; staged bytes and Large remain
// independent escapes. Zero wait keeps completion unbounded without a timer.
inline constexpr std::ratio<1, 2> kPolicyFraction{};

// Cold artifact selector: default IF/ID group policy, no detector/probe bits.
// tools/archive/tools/wbland_artifacts.py patches this immediate for the frozen pol0 arm.
__attribute__((noinline, noclone)) inline int default_policy() {
    int policy;
    asm volatile("mov $2, %0" : "=a"(policy));
    return policy;
}

inline void info(std::string& body, int policy, unsigned small_pipe, unsigned complete_visits,
                 int complete_wait_us = -1) {
    char line[384];
    std::snprintf(line, sizeof line,
                  "# Writeback\r\nwb_policy:%d\r\nwb_small_pipe:%u\r\nwb_complete_visits:%u\r\n"
                  "wb_complete_wait_us:%d\r\nwb_complete_wait_auto_floor_us:1000\r\nwb_complete_wait_auto_cap_us:4000\r\n"
                  "wb_complete_wait_basis:oldest_incomplete_op_age\r\n",
                  policy, small_pipe, complete_visits, complete_wait_us);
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
inline bool defer(Connection& c, const Settings& cfg, Reason* reason = nullptr,
                  const PassClock& clock = {}) {
    if constexpr (std::is_same_v<Connection, Client>) {
        if (cfg.policy == 2) {
            c.wb_wait_clear();
            const auto decision = wblat::decide(c, staged_bytes(c),
                                               [](const Op& op) { return reply_bytes(op); });
            const bool held = decision == wblat::Decision::Hold || decision == wblat::Decision::Empty;
            if (reason) *reason = held ? Reason::Deferred :
                decision == wblat::Decision::Complete ? Reason::Complete :
                decision == wblat::Decision::Single ? Reason::Single :
                decision == wblat::Decision::Bytes ? Reason::Large : Reason::Other;
            return held;
        }
    }
    c.wb_wait_clear();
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
    const unsigned small_pipe = cfg.small_pipe;
    const bool complete = n <= small_pipe;
    const unsigned half = (n * kPolicyFraction.num + kPolicyFraction.den - 1) / kPolicyFraction.den;
    const unsigned threshold = complete ? n : half;
    unsigned prefix = 0;
    // Both counters belong to IO, but Done can have holes. Neither head/tail nor
    // the threshold slot alone proves a contiguous prefix. At most ROB slots,
    // with early exit once either threshold is satisfied; retirement stays in WB.
    while (prefix < threshold) {
        auto& op = rob.at(head + prefix);
        if (op.state.load(std::memory_order_acquire) != OpState::Done) {
            // Only IO-owned metadata is read before Done. A newly dispatched
            // second cohort gets its own age budget even after a long first cohort.
            if (complete && cfg.complete_wait_us != 0) {
                const bool young = clock.now_us - op.wb_dispatch_us <= wait_us(cfg, clock);
                c.wb_wait_set(young);
                if (young) {
                    clock.defer_for(wait_us(cfg, clock) - (clock.now_us - op.wb_dispatch_us));
                } else {
                    if (units >= kWbufInline) return verdict(Reason::Units);
                    if (prefix >= half) return verdict(Reason::Half);
                }
            }
            break;
        }
        if (clock.latency && op.wb_latency_sample) {
            clock.latency->observe(clock.now_us, clock.now_us - op.wb_dispatch_us);
            op.wb_latency_sample = false;
        }
        // Reply assembly remains in writeback, in ROB order.
        // A Done scatter's byte size is unknown here; do not traverse its sub-ops.
        if (op.zc_ptr && op.zc_shard == Op::kScatterStateMarker) return verdict(Reason::Other);
        const size_t raw = reply_bytes(op);
        units += std::min(raw, kWbReplyUnit);
        bytes += raw;
        if (!complete && units >= kWbufInline) return verdict(Reason::Units);
        if (bytes >= kWbLargeBytes) return verdict(Reason::Large);
        ++prefix;
    }
    if (prefix >= threshold) return verdict(threshold == n ? Reason::Complete : Reason::Half);
    return verdict(Reason::Deferred, true);
}
template <class Connection>
inline bool defer(Connection& c, int policy = 1, unsigned small_pipe = kSmallPipe,
                  int32_t complete_wait_us = -1, const PassClock& clock = {}) {
    const Settings cfg{static_cast<uint8_t>(policy), static_cast<uint8_t>(small_pipe),
                       complete_wait_us};
    return defer(c, cfg, nullptr, clock);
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
    template <bool HasTls, bool kEp, class Loop, bool Coded = true, bool Strict = false>
    __attribute__((always_inline)) static inline uint32_t serve(Loop& loop) {
        using ServerType = std::remove_pointer_t<decltype(loop.srv_)>;
        uint32_t work = 0;
        uint32_t served = 0;
        // Recompute over this captured FIFO, including the pre-park sweep. A
        // completed, served or dead connection must not leave a stale deadline.
        loop.wb_clock_.park_wait_us = UINT32_MAX;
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
            loop.pending_serve_.pop_front();
            ++visits;
            if constexpr (requires { loop.wb_group_begin(*c); }) loop.wb_group_begin(*c);
            // Freeze the acquired Done prefix before WB can observe additional completions.
            // Only the strict instantiation samples the visibility frontier.
            uint64_t strict_limit = 0;
            if constexpr (Strict) {
                if (!c->dead()) {
                    strict_limit = loop.strict_retire_limit(*c);
                    if (strict_limit == c->rob().flush_id() && !c->rob().quiesced() &&
                        c->rob().at(strict_limit).state.load(std::memory_order_acquire) == OpState::Done) {
                        loop.wb_group_end(*c);
                        loop.pending_serve_.push_back(c); // keep FIFO lifetime pin, never go dormant
#if !TOMO_STRICT_BUILD
                        ++work; // v1 default body retained for binary identity
#endif
                        continue;
                    }
                }
            }
            Reason reason = Reason::Other;
            const bool held = !c->dead() && defer(*c, loop.wb_config_, &reason, loop.wb_clock_);
            if constexpr (requires { loop.wb_group_end(*c); }) loop.wb_group_end(*c);
            if (!c->dead()) {
                if constexpr (requires { loop.wb_note_reason(reason); }) loop.wb_note_reason(reason);
            }
            if (held) {
                // defer records the earliest finite deadline without reporting
                // useful work. The IO loop may park until it or a wake arrives.
                // Keep the lifetime pin; a younger eligible connection may pass this head.
                if constexpr (requires { loop.wb_group_hold(*c); }) {
                    if (loop.wb_config_.policy == 2) { loop.wb_group_hold(*c); continue; }
                }
                loop.pending_serve_.push_back(c);
                continue;
            }
            c->wb_wait_clear();  // served or dead: leaving the FIFO
            c->set_serve_pending(false);
            // Closing conns MUST still be served -- their ROB has to drain before quiesce can let
            // loop.close_client finish. Only corpses (freed-pending) are skippable.
            if (c->dead()) continue;
            served++;
            wblat::SendScope wb_group_cut(*c, loop.wb_config_.policy == 2);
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
                } else return 0;
            }();
            // Strict prefix cuts, like unfinished groups, must stay reachable
            // in every policy even when their Done notices
            // were consumed before this bounded drain. This scope also covers
            // suppressed replies and transport-specific early exits.
            struct GroupPending {
                Loop& loop; Client* client;
                ~GroupPending() {
                    if ((Strict || loop.wb_config_.policy == 2) && !client->dead() &&
                        !client->rob().quiesced() && !client->serve_pending()) {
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
