// Key positions, shared with the scatter engine. Call after arity and database
// stamping. A plan borrows no argv storage. A zero key_count means that
// independence cannot be proved, including barriers and undeclared effects.
#pragma once
#include "command.h"
#include "../exec/op.h"

namespace tomo {

enum class XshardKeyUse : uint8_t { Read, SnapshotWrite };

struct XshardKeySpan {
    uint32_t first = 0;
    uint32_t count = 0;
    uint32_t step = 1;
    XshardKeyUse use = XshardKeyUse::Read;
};

// Every supported argv shape is at most two ordered spans: destination/source forms deliberately
// keep their execution-sensitive order. This is stack-only classification state, not arena state.
struct XshardKeyPlan {
    XshardKeySpan spans[2];
    uint32_t span_count = 0;
    uint32_t key_count = 0;
};

// Preparation has two instantiations. Keep its formerly singleton leaves inline so ordinary
// scatters do not gain calls just because the script specialization also uses these helpers.
[[gnu::always_inline]] inline uint32_t key_arg_for(const XshardKeyPlan& keys, uint32_t key,
                                                   bool snapshot_writes_only = false) {
    for (uint32_t i = 0; i < keys.span_count; i++) {
        const XshardKeySpan& span = keys.spans[i];
        if (snapshot_writes_only && span.use != XshardKeyUse::SnapshotWrite) continue;
        if (key < span.count) return span.first + key * span.step;
        key -= span.count;
    }
    std::abort();
}

inline bool command_point_route(const Op& op) {
    if (!op.spec) return false;
    constexpr uint32_t nonpoint =
        CmdFlags::AllShards | CmdFlags::RandomShard | CmdFlags::CursorShard |
        CmdFlags::ConfigRoute | CmdFlags::MultiShard | CmdFlags::ScriptRoute | CmdFlags::Blocking |
        CmdFlags::Transaction | CmdFlags::StreamRoute | CmdFlags::SubcmdRoute;
    return !(op.spec->flags & nonpoint) && op.spec->first_key > 0 &&
           op.spec->last_key == op.spec->first_key && op.spec->key_step == 1 &&
           static_cast<uint32_t>(op.spec->first_key) < op.argc();
}

XshardKeyPlan command_scatter_keys(const Op& op);

inline XshardKeyPlan command_keys(const Op& op) {
    if (!op.spec) return {};
    if (command_point_route(op)) {
        const auto use = op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)
                             ? XshardKeyUse::SnapshotWrite : XshardKeyUse::Read;
        return {{{static_cast<uint32_t>(op.spec->first_key), 1, 1, use}}, 1, 1};
    }
    constexpr uint64_t opaque = CmdFlags::AllShards | CmdFlags::AlwaysBroad | CmdFlags::ScriptRoute |
                                CmdFlags::Transaction | CmdFlags::Blocking | CmdFlags::ConfigRoute;
    if ((op.spec->flags & opaque) || !(op.spec->flags & CmdFlags::MultiShard)) return {};
    return command_scatter_keys(op);
}

// MOVE's second argument is still the DB number until scatter lowering.
// The physical destination has already been stamped from the same map.
inline Slice command_key(const Op& op, const XshardKeyPlan& keys, uint32_t index) {
    const auto arg = key_arg_for(keys, index);
    if constexpr (!kSingleDatabase) {
        if (arg == 2 && op.cmd_name().eq_icase("move")) {
            Slice dest = op.arg(1);
            dest.set_namespace(op.secondary_db);
            return dest;
        }
    }
    return op.arg(arg);
}

}  // namespace tomo
