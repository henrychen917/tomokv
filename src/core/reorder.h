// Advisory parser ranks for the held-inbox scheduler. Only reorder.cc includes
// this in production. No predecessor hints, carry window or priority-pick queues
// remain; held lifetimes and service belong to reorder_held.h.
#pragma once
#include <cstdint>
#include "genthread_pipeline.h"
#include "thread.h"
#include "orthog.h"
#include "reorder_learn.h"
#include "../net/conn.h"
#include "../cmd/command.h"

namespace tomo::r7 {

inline constexpr uint32_t kExReorderSpecial =
    CmdFlags::Admin | CmdFlags::ConnLocal | CmdFlags::AllShards | CmdFlags::RandomShard |
    CmdFlags::CursorShard | CmdFlags::ConfigRoute | CmdFlags::ScriptRoute | CmdFlags::PubSub |
    CmdFlags::Blocking | CmdFlags::Transaction | CmdFlags::StreamRoute | CmdFlags::SubcmdRoute;

// A negative Task::shard always routes via Op::shard. The IO prediction
// controls the first-hole hint only. Admission rewrites it on the owner.
inline void parser_stamp(Task& task, const CommandSpec& spec, const Op& op, bool late) {
    if (spec.flags & kExReorderSpecial) return;
    task.shard = late || op.atomic_hazard() ? ~int32_t{2} : ~int32_t{1};
}

// Only the ordinary one-owner path participates. Every special mechanism is a hard
// barrier in the incoming sequence: queued ordinary work drains before it executes.
#ifdef TOMO_HELD_UNIT
inline thread_local unsigned held_candidate_calls = 0;
#endif
inline bool candidate(const Task& task, uint8_t& length) {
#ifdef TOMO_HELD_UNIT
    ++held_candidate_calls;
#endif
    if (!task.client || task.scatter) return false;
    const Op& op = task.client->rob().at(task.op_id);
    if (!op.spec || op.has_blocking_state()) return false;
    // MultiShard is deliberately absent: a same-owner MGET/MSET local-fast task is ordinary
    // here. A real scatter has task.scatter set and returned above.
    if (op.spec->flags & kExReorderSpecial) return false;
    length = task.shard == ~int32_t{1} ? 0 : 2;
    // There is no O(1) class pointer from an op to an exact parked atomic predecessor. The
    // immutable publish-time hazard bit says an older own atomic group existed; Long is the
    // safe upper bound without a deque scan or a per-connection scheduler table.
    if (op.atomic_hazard()) length = static_cast<uint8_t>(CommandLengthClass::Long);
    return true;
}

// Cold capability selector retained for exact-layout envelope controls. It no
// longer selects a shadow scheduler; false delegates to ordinary admission.
bool shadow_available();
inline bool priority_enabled(uint32_t requested) {
    TOMO_R7_PATH();
    return requested != 0;
}
}  // namespace tomo::r7
