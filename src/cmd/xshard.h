// xshard.h -- arena-backed scatter/gather lowering for multi-key commands.
#pragma once
#include "../core/plain_read_holds.h"
#include "../net/rob.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>
#include "../store/flatstore.h"

namespace tomo {

class Client;
class LoopSignals;
class Op;
class Ring;
class Server;
class Shard;
class ThreadCtx;
struct AofOwnerContext;
struct ScatterState;
struct Task;
struct ScatterDispatch;

enum class XshardStringStoreResult : uint8_t { Stored, Oom, InsertFailed, Maxmemory };
XshardStringStoreResult xshard_store_string(Shard& shard, Slice key, uint64_t hash, Slice value,
                                            int64_t expire_at_ms = -1, bool integer_encode = true,
                                            bool reserve_ttl_slot = false);
XshardStringStoreResult xshard_store_string_notify(Shard& shard, Slice key, uint64_t hash,
                                                   Slice value, int64_t expire_at_ms = -1,
                                                   bool integer_encode = true,
                                                   bool reserve_ttl_slot = false);
KvObj* xshard_make_string(Slice key, Slice value, int64_t expire_at_ms = -1,
                          bool integer_encode = true, bool reserve_ttl_slot = false,
                          FlatStore* store = nullptr, bool free_only = false);
KvObj* xshard_make_atomic_string(Shard& shard, Slice key, Slice value, int64_t expire_at_ms = -1,
                                 bool integer_encode = true, bool reserve_ttl_slot = false);

// Multi-key pops choose a key after their first-hop probes, then ask that key's live owner to do
// the mutation.  Keeping these helpers in the type lanes preserves their cursor/encoding rules and
// the ObjectSizeTracker finish-before-erase contract instead of replaying a stale whole-object
// image on hop two.
enum class XshardPopResult : uint8_t { Popped, Missing, WrongType, Oom };
XshardPopResult xshard_pop_list(Shard& shard, Slice key, uint64_t hash, bool left, uint64_t count,
                                std::vector<std::string>& elements);
XshardPopResult xshard_pop_zset(Shard& shard, Slice key, uint64_t hash, bool maximum,
                                uint64_t count, std::vector<std::string>& members,
                                std::vector<double>& scores);

// Element movers probe only the selected source element in hop one, then ask each live owner to
// perform its half of the mutation in hop two.  Unlike ObjectImage replay, these helpers preserve
// unrelated writes that landed between the hops.  The list removal's expected value makes the
// ordinary edge case O(1); if a concurrent same-edge push displaced it, the owner removes the
// closest matching value from that edge instead of deleting the concurrent element.
enum class XshardElementResult : uint8_t { Ok, Missing, WrongType, Oom, Maxmemory, InsertFailed };
XshardElementResult xshard_peek_list(KvObj* object, bool left, std::string& element);
XshardElementResult xshard_remove_list_element(Shard& shard, Slice key, uint64_t hash, bool left,
                                               Slice expected);
XshardElementResult xshard_push_list_element(Shard& shard, Slice key, uint64_t hash, bool left,
                                             Slice element);
XshardElementResult xshard_set_contains(KvObj* object, Slice member, bool& contains);
XshardElementResult xshard_remove_set_element(Shard& shard, Slice key, uint64_t hash, Slice member);
XshardElementResult xshard_insert_set_element(Shard& shard, Slice key, uint64_t hash, Slice member);

enum class ScatterPrepare : uint8_t { NotScatter, Ready, Backpressure, Error };
// Defer keeps the owner inbox running while an administrative rendezvous waits
// for other owners. Retry retains the existing ordered, owner-parking retry.
enum class ScatterTaskResult : uint8_t { Complete, Retry, Defer };
enum class ScatterFinish : uint8_t { Waiting, Retry, CommitQueued, Final };

// ONE PUBLISHED READ CUT, whoever holds it.  A read that resolves its fragments on several owners
// needs the versions its cut names to survive until the last fragment has answered, and the only
// thing that keeps cleanup off them is the floor its owning IO thread publishes.  The floor slot is
// per IO THREAD (Server::atomic_read_floors_), so exactly one object per thread may write it: that
// thread's ScatterArenaPool.  Factoring the four bookkeeping fields out of ScatterState lets a
// transaction (MultiExecState) hold a cut through the same pool and the same exact-minimum
// arithmetic, instead of being locked out of the machinery because it carries a pool of its own.
struct SnapshotCut {
    uint64_t snapshot = UINT64_MAX;
    uint32_t snapshot_slot = std::numeric_limits<uint32_t>::max();  // owning IO's unresolved set
    bool snapshot_registered = false;
    std::atomic<bool> snapshot_complete{false};
};

// The common arena size is deliberately a size class, not a maximum command size.  The owning IO
// thread recycles these blocks after ROB retirement; larger shapes use exact-size heap blocks.
// Keeping the freelist here (rather than in ScatterState) makes cross-thread frees impossible by
// construction.
class ScatterArenaPool {
public:
    ScatterArenaPool() = default;
    ~ScatterArenaPool();
    ScatterArenaPool(const ScatterArenaPool&) = delete;
    ScatterArenaPool& operator=(const ScatterArenaPool&) = delete;

private:
    friend ScatterPrepare xshard_prepare_flush(Server&, Op&, ScatterArenaPool&, uint32_t, uint64_t,
                                               ScatterDispatch&, bool);
    friend ScatterPrepare xshard_prepare(Server&, Op&, ScatterArenaPool&, uint32_t, uint64_t,
                                         ScatterDispatch&, bool, Client*);
    template <bool ScriptOnly>
    friend ScatterPrepare xshard_prepare_body(Server&, Op&, ScatterArenaPool&, uint32_t, uint64_t,
                                              ScatterDispatch&, bool, Client*);
    friend void xshard_destroy(ScatterState*, ScatterArenaPool&, uint32_t);
    friend void xshard_retire(Server&, ThreadCtx&, Ring&, Client&, Op&, ScatterArenaPool&, uint32_t,
                              void*, void (*)(void*, int32_t, const char*), void (*)(void*));
    static constexpr uint32_t kCached = 64;
    static constexpr size_t kCommonBytes = 16384;  // holds MGET-8 layouts at the 1KB inline slot
    void* acquire(size_t bytes, bool& pooled);
    void release(void* ptr, bool pooled);
    void defer_destroy(ScatterState* state);

public:
    static constexpr uint32_t kReapBudget = 32;
    uint32_t reap_deferred(uint32_t budget = kReapBudget);
    size_t deferred_waiting() const { return deferred_destroy_.size(); }
    uint32_t deferred_last_examined() const { return deferred_last_examined_; }
    uint32_t refresh_snapshot_floor(Server& server, uint32_t owner_io);
    // `limit` is the per-IO-thread snapshot window; the script engine passes its own.
    bool can_register_snapshot(uint32_t limit = 8) const;
    // CALLER CONTRACT: both run on the IO thread that owns this pool, `owner_io` is that thread's
    // id, and the bracket must enclose every fragment that resolves under the cut -- register
    // before the tasks are posted, unregister only after the last one has answered.  register may
    // advance cut->snapshot to a confirmed newer sequence (the hazard-pointer handshake), so read
    // it back rather than reusing the value you asked for.
    bool register_snapshot(Server& server, SnapshotCut* cut, uint32_t owner_io);
    void unregister_snapshot(Server& server, SnapshotCut* cut, uint32_t owner_io);
    uint64_t plain_hold_begin(Server& server, PlainReadHold& hold, uint64_t cut,
                              uint16_t next_id, uint8_t& bucket, uint32_t owner_io);
    static void plain_hold_cover(PlainReadHold& hold, uint8_t bucket, uint16_t end) {
#ifdef TOMO_TORNREG_PER_READ
        // Negative control: each registration already names its own exclusive end.
        (void)hold; (void)bucket; (void)end;
        return;
#endif
        if (!bucket) return;
        uint16_t& previous = bucket == 1 ? hold.a_end : hold.b_end;
        if (static_cast<int16_t>(end - previous) > 0) previous = end;
    }
    void plain_hold_retire(Server& server, PlainReadHold& hold, uint64_t flush,
                           bool quiesced, uint32_t owner_io);
    void plain_hold_discard(Server& server, PlainReadHold& hold, uint32_t owner_io);
    uint64_t confirmed_snapshot_cut() const { return confirmed_snapshot_cut_; }
    const PlainReadHolds& plain_hold_stats() const { return holds_; }

private:
    void publish_snapshot_floor(Server& server, uint32_t owner_io);
    void* cached_[kCached] = {};
    uint32_t count_ = 0;
    // Only unresolved cuts participate in the floor. Atomic work bounds this set at eight; in a
    // read-only interval it is ROB-bounded instead, so the cached minimum/count below make insert
    // and arbitrary removal O(1) without weakening the exact published floor.
    std::vector<SnapshotCut*> unresolved_snapshots_;
    std::vector<ScatterState*> deferred_destroy_;
    size_t deferred_cursor_ = 0;
    uint32_t deferred_last_examined_ = 0;
    uint64_t observed_snapshot_completions_ = 0;
    uint64_t unresolved_snapshot_floor_ = UINT64_MAX;
    uint32_t unresolved_floor_refs_ = 0;
    uint64_t published_snapshot_floor_ = UINT64_MAX;
    PlainReadHolds holds_;
#ifdef TOMO_TORNREG_PER_READ
    // Negative-control image only. Production uses the ROB's two bounded buckets.
    struct PerReadHold { PlainReadHold* connection; uint16_t slot, end; };
    std::vector<PerReadHold> per_read_holds_;
#endif
    uint64_t confirmed_snapshot_cut_ = 0;
};

// The already-bound carrier distinguishes opaque blocking payloads. Task identity
// and payload type are checked before inspecting published unit metadata.
bool xshard_weave_unit(const Task& task, const Op& op);

struct WeaveKey { uint64_t hash; Slice key; uint32_t value_size; bool write; bool unit = false; };
// Copies published wave metadata or immutable EXEC claims; no store lookup.
// A null output counts keys without copying slices.
// Optional keyless (initialized false by caller) marks deliberately empty unit
// visits for admission; missing groups/disabled hints never set it.
uint32_t xshard_weave_keys_impl(const Task&, const Op&, int32_t, WeaveKey*, uint32_t, bool*);
inline uint32_t xshard_weave_keys(const Task& task, const Op& op, int32_t shard,
                                 WeaveKey* keys, uint32_t cap, bool* keyless = nullptr) {
#ifdef TOMO_EX_WEAVE_WRONG_SHARD
    ++shard; // Negative control: accessor selects a different fragment.
#endif
    return xshard_weave_keys_impl(task, op, shard, keys, cap, keyless);
}

struct ScatterDispatch {
    ScatterState* state = nullptr;
    uint32_t nshards = 0;
    bool barrier = false;
    bool atomic_write = false;
};

// Parses command-specific options and coalesces request key positions by shard.  Error means a
// complete RESP error is already in op; Ready owns `state` until destroy or final completion.
ScatterPrepare xshard_prepare(Server& server, Op& op, ScatterArenaPool& pool, uint32_t owner_io,
                              uint64_t origin_conn_id, ScatterDispatch& dispatch,
                              bool force_atomic = false, Client* origin_client = nullptr);
[[gnu::cold, gnu::noinline]] ScatterPrepare xshard_prepare_flush(Server&, Op&, ScatterArenaPool&,
                                                                 uint32_t, uint64_t,
                                                                 ScatterDispatch&, bool);
[[gnu::cold, gnu::noinline]] bool xshard_flush_command(const Op&);
uint32_t xshard_flush_snapshot_progress(Server&, ThreadCtx&);
int32_t xshard_dispatch_shard(const ScatterDispatch& dispatch, uint32_t index);
void xshard_destroy(ScatterState* state, ScatterArenaPool& pool, uint32_t owner_io);
// Prepared states may already carry pre-counted owner lifetime pins. A caller that proves no task
// was published must abandon through this arm so those phantom pins cannot enter deferred teardown.
void xshard_abandon_unpublished(ScatterState* state, ScatterArenaPool& pool, uint32_t owner_io);

// Called by the connection-owning IO thread immediately before the ROB slot is staged.  It builds
// final RESP bytes/segments, transfers every gathered borrow to the connection segment queue, and
// then returns the arena to this IO thread's pool.
void xshard_retire(Server& server, ThreadCtx& self, Ring& ring, Client& client, Op& op,
                   ScatterArenaPool& pool, uint32_t owner_io, void* release_ctx,
                   void (*release_fn)(void*, int32_t, const char*), void (*suppressed_fn)(void*));

// Same-owner commands are ordinary tasks (Task::scatter == nullptr).  The marker and gate cursor
// reuse otherwise-idle zero-copy descriptor fields, preserving sizeof(Op).
bool xshard_is_local(const Op& op);
void xshard_aof_emit(const Task& task, Shard& shard, Op& op, AofOwnerContext& context);
void xshard_aof_emit_local(Shard& shard, Op& op, AofOwnerContext& context);
FlatStore::SnapshotWriteResult xshard_local_snapshot_prepare(Op& op, Shard& shard);

// Snapshot write gate.  A scatter task may name several mutation keys; progress is remembered in
// the heap group so Pending resumes at exactly the same key on the next owner pass.
FlatStore::SnapshotWriteResult xshard_snapshot_prepare(const Task& task, Shard& shard);

// Executes one bounded owner pass.  KEYS may return Retry; all other tasks complete in one pass.
ScatterTaskResult xshard_execute(const Task& task, Shard& shard, Op& op, uint32_t owner_thread_id);
// Visits the hashes represented by one completed owner task. Weighted placement calls this only
// on the sampled path, keeping ScatterState's private grouping layout out of ExLoop.
void xshard_visit_task_hashes(const Task& task, void* context, void (*visit)(void*, uint64_t));
bool xshard_task_should_defer(Server& server, Shard& shard, const Task& task, Op& op);
// DEBUG-only #77 probe. Fragment entry latches per-key atomic_needs_version answers in process-
// cold state; xshard_execute consumes them immediately before the actual lookups.
void xshard_tripwire_fragment_begin(const Task& task, Shard& shard, Op& op);
void xshard_tripwire_fragment_execute(const Task& task, Shard& shard, Op& op, bool plain_path,
                                      uint64_t cut);
bool xshard_tasks_share_key(const Task& older, Op& older_op, const Task& younger, Op& younger_op,
                            int32_t shard_id);
// True for a scatter task whose group names no keys (KEYS, exact DBSIZE, FLUSHDB/FLUSHALL): it
// reads or clears the owner's whole keyspace, so its program-order dependency is per-owner rather
// than per-key.  Used only to attribute the ordering hold that keeps such a walker behind an
// older same-connection task on the same shard.
bool xshard_task_is_whole_owner(const Task& task);
// IO-only policy-2 cold query. The caller proves the Op has an IO-attached scatter.
// Only immutable routing and acquired fragment-completion bytes are inspected.
bool xshard_wb_queued(const Op&, uint64_t owners_lo, uint64_t owners_hi);

// Counts a completed owner and, for the last owner, either serializes the final reply, queues the
// completed group for this executor pass's commit batch, or publishes a fully-preflighted second
// hop. Final means the caller must publish OpState::Done and notify IO; CommitQueued means the
// caller must append the task to the allocation-free executor-local batch and leave the Op issued.
ScatterFinish xshard_complete(Server& server, ThreadCtx& self, Ring& ring, const Task& task,
                              Op& op);
ScatterFinish xshard_complete_iofused(Server& server, ThreadCtx& self, Ring& ring, const Task& task,
                                      Op& op);
void xshard_queue_commit(Server& server, ThreadCtx& self, const Task& task);
using XshardCommitNotify = void (*)(void*, Client*);
void xshard_flush_commits(Server& server, ThreadCtx& self, Ring& ring, void* notify_context,
                          XshardCommitNotify notify);
void xshard_flush_commits_timed(Server& server, ThreadCtx& self, Ring& ring, void* notify_context,
                                XshardCommitNotify notify);

// Ordinary one-key operations only enter this path when their key already has an MVCC record.
// Reads bind the current committed cut; writes first install a deep-cloned, freshly-ticketed
// version so collection handlers may continue mutating in place without touching a predecessor.
struct PlainForeignReadScope {
    struct Key {
        uint64_t hash;
        Slice key;
    };
    std::vector<Key> keys;
    bool active = false;
    bool poisoned = false;
};
bool xshard_plain_prepare(Server& server, Shard& shard, Op& op, uint64_t origin_conn_id,
                          PlainForeignReadScope& foreign_scope);
void xshard_plain_finish(Shard& shard, PlainForeignReadScope& foreign_scope);
// Same-owner diagnostic surface, counting script activations that prepare versions.
uint64_t xshard_script_unit_prepares();
uint64_t xshard_plain_stale_cuts();  // DEBUG bug counter; must remain zero.
uint32_t xshard_cleanup_shard(Server& server, Shard& shard, uint32_t budget = 8);
uint32_t xshard_cleanup_shard_at(Shard& shard, uint64_t floor, uint64_t cleanup_cutoff,
                                 uint32_t budget = 8);

}  // namespace tomo
