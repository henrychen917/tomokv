// Immutable parser ranks for the held-inbox scheduler. Only reorder.cc includes
// this in production. No predecessor hints, carry window or priority-pick queues
// remain; held lifetimes and service belong to reorder_held.h.
#pragma once
#include <cstdint>
#include "genthread_pipeline.h"
#include "thread.h"
#include "orthog.h"
#include "reorder_learn.h"
#include "reorder_wb.h"
#include "../net/conn.h"
#include "../cmd/command.h"

namespace tomo::r7 {

inline constexpr uint32_t kExSchedClasses = static_cast<uint32_t>(CommandLengthClass::Count);
inline constexpr uint32_t kExReorderSpecial =
    CmdFlags::Admin | CmdFlags::ConnLocal | CmdFlags::AllShards | CmdFlags::RandomShard |
    CmdFlags::CursorShard | CmdFlags::ConfigRoute | CmdFlags::ScriptRoute | CmdFlags::PubSub |
    CmdFlags::Blocking | CmdFlags::Transaction | CmdFlags::StreamRoute | CmdFlags::SubcmdRoute |
    CmdFlags::FlipAsync;

// The low two bits of the negative Task::shard payload latch the rank. Shadow
// distances are gone, so the command byte needs only complement + word store.
inline uint8_t learned_length(const Task& task, uint8_t fallback) {
    if (task.shard >= 0) return fallback;
    const auto rank = static_cast<uint32_t>(~task.shard) & 3;
    return rank == 1 ? 0 : rank == 2 ? 2 : fallback;
}
inline void learn_stamp(Task& task, const ReorderLearn* learn) {
    if (!task.client || task.scatter || task.shard >= 0) return;
    const Op& op = task.client->rob().at(task.op_id);
    if (!op.spec || (op.spec->flags & kExReorderSpecial)) return;
    // Immutable rank in the existing payload, including the static fallback before an opinion exists.
    // The parser may inspect only metadata published before execution begins.
    const bool holdable = (op.spec->flags & CmdFlags::Readonly) &&
        !(op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite));
    const auto rank = !holdable ? uint8_t(0) : op.atomic_hazard() ? uint8_t(2) :
        learn->parser_rank(op);
    const uint32_t encoded = rank == 2 ? 2 : 1;
    task.shard = ~static_cast<int32_t>(encoded);
}

#ifdef TOMO_REORDER_STAMP_TEST
inline unsigned parser_stamp_control = 0;
#endif
// Ordinary parser publication already has the spec and Op. Command bytes include
// holdability and static fallback, so agreeing shapes need no ROB lookup or shape.
inline void parser_stamp(Task& task, const CommandSpec& spec, const Op& op,
                         const ReorderLearn& learn) {
#ifdef TOMO_REORDER_STAMP_TEST
    if (parser_stamp_control == 1) return;
    if (parser_stamp_control == 2) (void)learn.cell(op);
#endif
    if (__builtin_expect(op.atomic_hazard(), false)) {
        learn_stamp(task, &learn);
        return;
    }
    // Registry boot rejects more than 255 commands, below kLearnCommands (512).
    auto rank = learn.rank_by_command[spec.id].load(std::memory_order_relaxed);
    if (__builtin_expect(rank == 3, false))
        rank = learn.parser_rank(op) == 2 ? 2 : 1;
    task.shard = ~static_cast<int32_t>(rank);
}

inline Task learn_stamped(Task task, const ReorderLearn* learn) {
    learn_stamp(task, learn);
    // Reserved read-local demotion cannot refuse publication. Like initial
    // issue, it stays on the connection's IO thread and records only task bits.
    if (task.client && task.shard == ~int32_t{2}) task.client->reorder_mark_long(task.op_id);
    return task;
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
    length = static_cast<uint8_t>(command_length_class(*op.spec));
    if (__builtin_expect(length >= kExSchedClasses, false)) return false;
    length = learned_length(task, length);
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
