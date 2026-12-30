// blocking.h -- owner-only blocking list/zset waiters.
//
// The implementation is textually included by xshard.cc (blocking.inc), beside the scatter and
// atomic machinery whose publish path it extends.  Keep the public surface opaque: neither Op nor
// Task pays for blocking-only state, and shard owners remain the only threads that touch registries.
#pragma once

#include <cstdint>
#include <vector>
#include "../store/typeval.h"

namespace tomo {

class Client;
class Op;
class Ring;
class Server;
class Shard;
class ThreadCtx;
class ScatterArenaPool;
struct ScatterState;
struct Task;
struct LoopSignals;

struct BlockingState;

enum class BoundaryStage : uint8_t;
enum class BlockingPrepare : uint8_t { Ready, Error };
enum class BlockingSnapshotPrepare : uint8_t { Ready, Pending, Error };

struct BlockingDispatch {
    BlockingState* state = nullptr;
    uint32_t nshards = 0;
};

void blocking_bind_executor(Server* server, ThreadCtx* self, Ring* ring);
const ThreadCtx* blocking_bound_executor();  // null: this thread is no worker

BlockingPrepare blocking_prepare(Server& server, Client& client, Op& op, uint64_t op_id,
                                 BlockingDispatch& dispatch);
int32_t blocking_dispatch_shard(const BlockingDispatch& dispatch, uint32_t index);
void blocking_destroy_unpublished(BlockingState* state);
void blocking_start(BlockingState* state, uint32_t tasks);

// Blocking tasks use Task::scatter as an opaque carrier without growing the queue entry.  Op's
// marker distinguishes them from real ScatterState tasks before either pointer is dereferenced.
bool blocking_execute(Server& server, ThreadCtx& self, Ring& ring, const Task& task, Shard& shard,
                      Op& op);
// Earlier serverless fixtures still use these names. There is one
// physical task lane and one implementation of each blocking phase.
inline constexpr auto& blocking_execute_iofused = blocking_execute;
BlockingSnapshotPrepare blocking_snapshot_prepare(const Task& task, Shard& shard, Op& op);

// Called only behind Shard::has_blocking_waiters(), from mutations that can make a waited
// collection non-empty.
// The hash and namespace must name the same physical key, including after SWAPDB.
// Require the namespace explicitly so a publisher cannot silently search DB 0.
void blocking_publish_key(Shard& shard, uint64_t hash, const char* key, uint32_t key_len,
                          uint8_t ns);
void blocking_publish_list_op(Shard& shard, Op& op);
void blocking_publish_zset_op(Shard& shard, Op& op);
void blocking_publish_deleted(Shard& shard, Op& op);
bool blocking_defer_plain_publication(bool defer);
void blocking_script_publication_finished(bool previous);
void blocking_before_replacement(const Task& task, Shard& shard, Op& op);
void blocking_plain_mutation_published(Shard& shard, Op& op);
void blocking_cleanup_published(Shard& shard);
bool blocking_scatter_repark(Server& server, ThreadCtx& self, Ring& ring, ScatterState& state);

// Independent, owner-local maintenance classes sharing the grant of an owner turn.
struct BlockingFront {
    uint32_t timeouts = 0, dirty = 0;
};
BlockingFront blocking_owner_front(ThreadCtx& self, int64_t now, uint32_t cap);
bool blocking_owner_step(ThreadCtx& self, Ring& ring, int64_t now, bool timeout, uint32_t& next);
uint32_t blocking_serve_deferred_ready(ThreadCtx& self, Ring& ring);
bool blocking_owner_dirty_pending(ThreadCtx& self);
int64_t blocking_owner_deadline(ThreadCtx& self, int64_t deadline = INT64_MAX);

// Single-step driver for callers without an ExLoop (serverless owner fixtures).
inline uint32_t blocking_owner_cycle(Server&, ThreadCtx& self, Ring& ring, int64_t now,
                                     bool timers) {
    uint32_t next = 0;
    if (timers && blocking_owner_step(self, ring, now, true, next)) return 1;
    return blocking_owner_step(self, ring, now, false, next);
}
void blocking_atomic_published(Server& server, ThreadCtx& self, Ring& ring, ScatterState& state);
void blocking_scatter_mutation_published(const Task& task, Shard& shard, Op& op);
// The end of a database swap with blocked clients. The queues of every renamed database leave their
// shards (DatabaseMove) for the shards where the names live now (DatabasePlace), in the order in
// which they wait. Then every queue is served, before any fresh command (DatabaseServe). Each
// worker runs each step for its own shards, after every worker finished the step before.
void blocking_swap_step(Server& server, ThreadCtx& self, Ring& ring, BoundaryStage stage);

// IO-side connection barrier, move resume, cancellation and ordered retirement.
bool blocking_resume_move(Server& server, ThreadCtx& self, Ring& ring, Client& client,
                          ScatterArenaPool& pool);
// The IO still owes the blocked command its next step (blocking_resume_move). In every other phase
// an owner has the next word, and it rings the IO.
bool blocking_resume_owed(const Client& client);
inline constexpr auto& blocking_resume_move_iofused = blocking_resume_move;
bool blocking_cancel_client(Server& server, ThreadCtx& self, Ring& ring, Client& client);
// CLIENT UNBLOCK, on the connection's own IO. True only if this call ended a parked wait: data, the
// deadline or an earlier UNBLOCK may have won, and a command that has not parked is not blocked.
bool blocking_unblock_client(Server& server, ThreadCtx& self, Ring& ring, Client& client,
                             bool error_flavor);
void blocking_retire(Server& server, Client& client, Op& op, ThreadCtx& thread);
void blocking_scatter_retire(Server& server, Client& client, ScatterState& state);
void blocking_key_counts(const Server& server, uint64_t& keys, uint64_t& on_nokey);
bool blocking_stream_bounds(const BlockingState* state, uint32_t key_index, StreamID& cursor,
                            StreamID& upper, bool& bounded);
const std::vector<uint8_t>* blocking_stream_captured_payload(const BlockingState* state,
                                                             uint32_t key_index);
// A blocking command that looks at its keys as one unit (BlockingState::unit), seen from its scatter.
bool blocking_is_unit(const BlockingState* state);
bool blocking_last_look(const BlockingState* state);  // its deadline had passed when this run began
bool blocking_for_another(BlockingState* state, uint32_t key_index);
bool blocking_not_its_turn(const BlockingState* state);
const Client* blocking_asker(const BlockingState* state);  // null without a state
bool blocking_register_here(Shard& shard, BlockingState& state, uint32_t key_index);
bool blocking_registered(const BlockingState& state);
void blocking_note_registered(BlockingState& state);
bool blocking_unit_cursor(BlockingState* state, uint32_t key_index, const KvObj* object,
                          StreamID& cursor);
#if TOMO_STRICT_BUILD
bool blocking_settle_cursor(BlockingState& state, uint32_t key_index, const KvObj* object,
                            StreamID& cursor);
#endif
bool blocking_wants_dispatch(const Op& op);
bool blocking_namespace_quiesced(const Op& op);
// Adds the owners of all keys the blocked command names.
void blocking_participants(const Server& server, const Op& op, uint64_t owners[2]);
// No owner runs a fragment of this command, and none will before its own IO resumes it.
bool blocking_registry_only(const Op& op);

}  // namespace tomo
