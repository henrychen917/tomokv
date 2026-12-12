// Connection-wide conflicts in relaxed session order. Keep this at admission:
// publishing demoted reads to different owners does not order their effects.
#pragma once
#include "../net/conn.h"
#include "../cmd/command.h"

namespace tomo {

inline bool command_is_publish(const Op& op) {
    return op.spec && (op.spec->flags & CmdFlags::Publish);
}

// Cross-client escape controls must be runnable while an older owner/local read
// cannot finish inside the busy script's hook. Syntax/ACL/MULTI still use their
// normal handlers, and the ROB continues to order the replies.
inline bool command_is_busy_escape(const Op& op) {
    const auto name = op.cmd_name();
    if ((name.eq_icase("script") || name.eq_icase("function")) &&
        op.argc() == 2 && op.arg(1).eq_icase("kill")) return true;
    if (name.eq_icase("shutdown"))
        for (uint32_t i = 1; i < op.argc(); ++i)
            if (op.arg(i).eq_icase("nosave")) return true;
    return false;
}

inline bool command_is_broad_route(const Op& op) {
    const CommandSpec& spec = *op.spec;
    if (spec.flags & CmdFlags::StreamRoute) return false;
    if (spec.flags & CmdFlags::AlwaysBroad) return true;
    return spec.first_key != 0 && command_broad_arguments(op);
}

// The parser has already checked arity. Ordinary keyed rows take one flag test;
// only maybe-broad rows inspect argc/numkeys in the out-of-line helper.
__attribute__((always_inline)) inline bool command_is_broad_admission(const Op& op) {
    return (op.spec->flags & CmdFlags::BroadRoute) &&
           ((op.spec->flags & CmdFlags::AlwaysBroad) || command_broad_arguments(op));
}

// Relaxed order can have unfinished entries anywhere in the live window, unlike
// strict_all_finished()'s single unfinished youngest entry. Only broad admission
// and cold busy-escape recovery walk it. The IO owner cannot retire/reuse slots during this scan; completion
// is monotone to Done/AofWait, and acquire observes every older command's effects.
// AofWait has applied its effect but still owes durability/reply retirement.
template <bool IgnorePublish = false>
inline bool broad_all_finished(const Rob<kRobWindow>& rob) {
#ifdef TOMO_BROAD_ORDER_FLUSH_NEGATIVE_CONTROL
    return rob.quiesced();
#elif defined(TOMO_BROAD_ORDER_UNFINISHED_NEGATIVE_CONTROL)
    (void)rob;
    return true;
#else
    const uint64_t end = rob.dispatch_id();
    for (uint64_t id = rob.flush_id(); id != end; ++id) {
        const Op& op = rob.at(id);
        if constexpr (IgnorePublish) if (command_is_publish(op)) continue;
        const OpState state = op.state.load(std::memory_order_acquire);
        if (state != OpState::Done && state != OpState::AofWait) return false;
    }
    return true;
#endif
}

// Strict KILL/NOSAVE may complete behind a parked read. Until that exceptional
// prefix finishes, the youngest-slot strict predicate is insufficient. This cold
// owner is checked inside the existing barrier service, before buffered reparse.
inline void broad_release_busy_escape(Client& client) {
    if (client.barrier_held_by(BarrierOwner::BusyEscape) && broad_all_finished(client.rob()))
        client.barrier_release(BarrierOwner::BusyEscape);
}

// Arm only after successful publication, including cold IO/ordinary/scatter
// lowering exits. Refused attempts leave neither a barrier nor a consumed frame.
// Existing asynchronous owners keep their own barrier bit. Other broad routes
// use a distinct Broad owner through the parser's barrier_arm door. Publications
// own their conditional bit at pubsub_start_publish and release it on completion.
template <bool Enabled, typename Arm>
class BroadOrderPublication {
    Client* client_ = nullptr;
    uint64_t id_;  // initialized only on the cold arm path
    Arm arm_;
public:
    explicit BroadOrderPublication(Arm arm) : arm_(arm) {}
    void arm(Client* client) {
        if constexpr (Enabled) {
            client_ = client;
            id_ = client->rob().dispatch_id();
        }
    }
    __attribute__((always_inline)) ~BroadOrderPublication() {
        if constexpr (Enabled) {
#ifndef TOMO_BROAD_ORDER_NEGATIVE_CONTROL
            if (!client_ || client_->rob().dispatch_id() == id_ || client_->scatter_barrier())
                return;
            const OpState state = client_->rob().at(id_).state.load(std::memory_order_acquire);
            if (state != OpState::Done && state != OpState::AofWait)
                arm_(client_);
#endif
        }
    }
};

}  // namespace tomo
