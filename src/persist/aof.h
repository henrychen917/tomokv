// aof.h -- single-file AOF with owner-private logical shard streams.
//
// Executors serialize objects they own and post chunks; they never open or write files. One fixed
// IO thread drains all producer channels into one physical stream. appendonly=no leaves no channel,
// chunk, or producer allocation behind.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "aof_stream_owner.h"
#include "recovery_stream.h"
#include "storage_io.h"
#include "../core/signal.h"
#include "../snapshot/format.h"

struct io_uring_sqe;

namespace tomo {

struct AofIoRequest;
struct BootRecovery;
struct AofManifestData;

class Config;
enum class AppendFsyncPolicy : uint8_t;
enum class PersistIoEngine : uint8_t;
class FlatStore;
class Client;
class Op;
class Ring;
class Server;
class Shard;
class SnapshotLoadPlan;
class ThreadCtx;

#ifdef TOMO_PERSISTFIX_TEST
struct PersistFixHooks {
    inline static void (*shutdown_wait)() = nullptr;
};
#endif

inline constexpr uint32_t kAofChunkBytes = 64 * 1024;
// The period that the word everysec names, and for how long the log may owe an owner's record before
// that owner waits: two of them, as in Redis (aof_flush_postponed_start).
inline constexpr uint64_t kAofPeriodNs = 1000000000, kAofOwedNs = 2 * kAofPeriodNs;

enum AofFrameFlags : uint32_t {
    AofFrameLargeBegin = 1u << 0,
    AofFrameLargeEnd = 1u << 1,
};

enum class AofRecordKind : uint8_t {
    Put = 1,
    Del = 2,
    Flush = 3,
    Timestamp = 4,
    GroupPut = 5,
    GroupDel = 6,
    GroupCommit = 7,
    DatabaseMap = 8,
    GroupDatabaseMap = 9,
    GroupFlush = 10,
    FunctionRestore = 11,
    // strict13aof: control records of the strict engine's commit-order log. GroupAbort fills the
    // order slot of a group whose GCMT was reserved before its decision and that then aborted
    // (group field: its ticket, 0 when none was drawn; expire field: the slot). OrderOrigin opens
    // an order domain: every later slot of this writer session is >= its group field. Readers
    // before 1.2 refuse both (control records other than FunctionRestore/GroupCommit).
    GroupAbort = 12,
    OrderOrigin = 13,
};

enum class AofRewriteDebugStage : uint8_t {
    None = 0,
    BeforeMark = 1,
    BeforeManifest = 2,
    AfterManifest = 3,
};

struct AofGroupDependency {
    uint32_t sid = 0;
    uint32_t sequence = 0;
};

struct AofChunk;

// Allocated only for a live atomic group while AOF is enabled. Owners retain this decision while
// serializing private candidates; the writer retains it until every named shard fragment precedes
// the GCMT record. The dependency fields below are writer-private after construction.
struct AofGroupDecision {
    // The GCMT frame, reserved with the group: once the group is decided there is nothing left to
    // allocate that could keep its decision out of the log. With it its node in the writer's list
    // of control frames, for when the channel is full.
    std::unique_ptr<AofChunk> commit;
    std::list<std::unique_ptr<AofChunk>> commit_node;
    uint64_t client_id = 0;
    uint64_t floor =
        0;  // the newest ticket when the group was made. It draws its own later, so a larger one
    std::atomic<uint64_t> ticket{0};
    std::atomic<bool> aborted{false};
    std::atomic<bool> commit_enqueued{false};
    std::vector<uint32_t> participants;
    std::vector<AofGroupDependency> dependencies;
    std::vector<uint8_t> dependency_seen;
    uint32_t missing = 0;  // how many of them have no place in the file yet
    // Its marker waits at the writer for a fragment that is not in the file yet, or for the marker of a group
    // that this one stands on, and where (AofManager::waiting_commits_). The writer's own, like `followers`: the
    // groups whose markers wait for this one.
    bool marker_waits = false;
    std::list<std::unique_ptr<AofChunk>>::iterator marker;
    std::vector<std::shared_ptr<AofGroupDecision>> followers;
    uint32_t fragments_written = 0;
    // What this group can have read in shards where it logs nothing (AofReads): groups that were in the window there,
    // and how far the shard's stream went to the end of the last group that had left it.
    std::vector<std::shared_ptr<AofGroupDecision>> after;
    std::vector<std::pair<uint32_t, uint32_t>> after_places;  // shard, sequence of the frame + 1
    // Its decision is near: others can see it before the log knows the ticket. Set before the ticket is drawn.
    std::atomic<bool> deciding{false};
    // A marker waits to hear how it ends (aof_abort_decided).
    std::atomic<bool> awaited{false};
    // The marker has its place in the file, so whatever comes later stands on a whole group.
    std::atomic<bool> settled{false};
#if TOMO_STRICT_BUILD
    // The commit-order slot of its marker, set before the ticket. The fragments carry no slot: who
    // shows one of them waits for this one (post_chunk).
    uint64_t slot = 0;
#endif
};

struct AofChunk {
    AofChunk() = default;
    AofChunk(const AofChunk&) = delete;
    AofChunk& operator=(const AofChunk&) = delete;
    // The frames of a long record go one by one, never one inside the other's destructor.
    ~AofChunk() {
        for (std::unique_ptr<AofChunk> rest = std::move(next); rest;) rest = std::move(rest->next);
    }
    storage::Charge charge;         // released last, after owned vectors
    uint64_t payload_checksum = 0;  // sealed data only, after ticket patching
    int32_t sid = -1;
    uint32_t sequence = 0;
    uint64_t post_sequence = 0;
    uint32_t flags = 0;
    uint32_t records = 0;
    std::vector<uint8_t> bytes;
    std::shared_ptr<AofGroupDecision> group;
    std::vector<uint32_t> group_ticket_offsets;
    std::vector<uint64_t> receipt_clients;  // last frame of each connection's record
    bool group_fragment_last = false;
    bool group_commit = false;
    // A fragment of a group over several shards that has changed nothing here: nothing can stand on it.
    bool changes_nothing = false;
    // Holds the database map: a reply of any worker can show it, not only of the one that logged it.
    bool shown_everywhere = false;
    // A record larger than a frame is a run of frames that nothing may interrupt in the file. It
    // travels as one unit: its first frame owns the others in order (`next`), and goes to the
    // writer once, with all of them. While the record is still being serialized the first frame
    // names the last one (`tail`). Each frame keeps its own sequence, checksum and charge.
    std::unique_ptr<AofChunk> next;
    AofChunk* tail = nullptr;
    std::unique_ptr<AofChunk> after;  // storage::Line: the next unit of its shard
    AofChunk* last = nullptr;         // and, in the first one, the end of the line
    // Since when it waits, if it was refused or came to stand behind one that was. Zero: the channel's
    // own stamp says it, since it was offered in the pass that made it.
    uint64_t since = 0;
    // For storage::Owed, noted by the writer on the last frame of a unit: which channel brought it, and
    // the place behind it there. A marker has none: it waits for its group, not for the writer.
    uint64_t place = 0;
    uint32_t producer = 0;
    uint64_t aside =
        0;  // it has waited at the writer (AofManager::set_aside): which one of its channel's
#if TOMO_STRICT_BUILD
    // strict13aof: the commit-order slots this chunk completes (a plain record's slot sits in the
    // chunk holding its last byte; a GCMT/abort or FUNCTION chunk holds its one slot; a group
    // fragment holds none: its GCMT's slot covers it). They replace post_sequence as the writer's
    // written and durable frontier keys, so the reply gate's contiguous frontier is the
    // reader's order frontier.
    std::vector<uint64_t> slots;
#endif
};

// strict13aof: one writer session of the strict engine inside an increment file, opened by an
// OrderOrigin record. Its records carry commit-order slots; replay keeps exactly the slots of the
// contiguous run [origin, frontier] (and any slot below origin), so the restored data is a prefix
// of the session's commit order. Records before the first OrderOrigin (files of the default
// engine and of 1.1.7) and unslotted records keep the previous replay rules.
struct AofOrderDomain {
    uint64_t origin = 0;
    uint64_t frontier = 0;
    std::vector<uint64_t> section_start;
    // The reader's: slots behind a gap, until the gap closes or the file ends.
    struct Open {
        uint64_t records = 0;
        uint32_t controls = 0;
        bool complete = false;
        std::vector<uint64_t> tickets;
    };
    std::map<uint64_t, Open> open;
};

class AofReplayPlan : public RecoveryStreams {
public:
    uint32_t routing_version = 1;
    uint32_t shard_count = 0;
    uint32_t hash_kind = 0;
    uint64_t hash_seed = 0;
    uint64_t sip_k0 = 0;
    uint64_t sip_k1 = 0;
    uint64_t replayed_records = 0;
    uint64_t groups_skipped = 0;
    uint64_t ticket_floor = 0;  // Includes undecided fragments, not just GCMTs.
    std::vector<uint32_t> next_sequence;
    std::vector<std::string> function_journal;
    TicketSet committed_groups;
    std::vector<AofOrderDomain> order_domains;  // empty for files without an OrderOrigin
    uint64_t order_cut_records = 0;             // slotted records beyond their domain frontier
    // Per section: the units without their end marker, from where to where. The process that wrote such a one did not
    // live to end it. It goes to the end of the file, or to where the next process has gone on in it.
    std::vector<std::vector<std::pair<uint64_t, uint64_t>>> order_torn;
};

struct AofOwnerContext {
    uint32_t producer = 0;
    Ring* ring = nullptr;
    LoopSignals* signals = nullptr;
    uint64_t client_id = 0;
};

class /* TOMO_TOOL_BIND AofManager */ AofManager;

class AofProducer {
public:
    void init(AofManager* manager, int32_t sid, uint32_t next_sequence);
    bool enabled() const;
    int32_t sid() const { return sid_; }

    bool record_post_image(FlatStore& store, uint64_t hash, Slice key, AofOwnerContext& context,
                           uint64_t group = 0);
    bool record_post_image_buffered(FlatStore& store, uint64_t hash, Slice key, uint64_t group = 0);
    bool record_delete(Slice key, uint64_t group = 0);
    bool record_flush(int physical_db = -1, uint64_t client_id = 0);
    bool record_group_flush(int physical_db = -1);
    bool record_database_map(const uint8_t* mapping, uint64_t client_id = 0);
    bool record_group_database_map(const uint8_t* mapping);
    bool begin_group(const std::shared_ptr<AofGroupDecision>& group);
    bool record_group_post_image(FlatStore& store, uint64_t hash, Slice key);
    bool record_group_visible_post_image(FlatStore& store, uint64_t hash, Slice key);
    // A local batch serializes its detached values before the first physical change.
    bool record_group_candidate(Slice key, const KvObj* value);
    bool commit_local_group(const std::shared_ptr<AofGroupDecision>& group,
                            AofOwnerContext& context);
    bool finish_group();
    bool flush(AofOwnerContext& context);
    void abort_undecided_at_stop();
    bool has_pending() const { return build_ || !ready_.empty() || !staged_.empty(); }
    // Since when its oldest frame waits for room, the open one if there is no other. Zero: none does.
    uint64_t waiting_since() const { return next_frame() ? next_frame()->since : 0; }
    // While frames of this owner wait, the writer's room goes to the oldest of them, of whatever shard
    // (ExLoop::aof_post_oldest). `line_up` is a flush that offers nothing: the open frame stays open and grows
    // until its turn comes, so that a log that is behind gets few frames and not many small ones. `post_front`
    // offers one frame. False: there is no room.
    void line_up(uint64_t pass = 0);
#if !TOMO_STRICT_BUILD
    bool has_window() const { return !staged_.empty(); }
    uint64_t waiting_ticket() const {
        const AofChunk* frame = next_frame();
        return frame && frame->group ? frame->group->ticket.load(std::memory_order_relaxed) : 0;
    }
#endif
    bool post_front(AofOwnerContext& context);
    // The groups in the window that somebody can have seen, and the place behind those that have left it.
    void groups_here(std::vector<std::shared_ptr<AofGroupDecision>>& into) const;
    uint64_t groups_until() const { return newest_; }
    // Replay applies the plain records one command writes on this producer between begin_unit and
    // end_unit whole or not at all. Single-record commands need no unit.
    // Default engine: a frame is whole or absent after a crash, so a unit stays inside one frame.
    // One that does not fit becomes a group with this shard as its only participant.
    // strict13aof: they form one commit-order unit: they share one slot, all but the end are marked
    // joined (kAofUnitJoined in the group field), and an end marker (a Timestamp-kind record of
    // type kAofUnitEndType naming the slot) completes it.
    void begin_unit();
    bool end_unit(AofOwnerContext* context);

private:
    friend class AofManager;
    void discard_failed();
    struct PendingGroup {
        std::shared_ptr<AofGroupDecision> decision;
        std::unique_ptr<AofChunk> build;
        std::vector<std::unique_ptr<AofChunk>> chunks;
        bool quiet = true;  // its records delete keys that were not there
    };
    struct StagedItem {
        std::unique_ptr<AofChunk> plain;
        PendingGroup group;
    };
    bool record_post_image_impl(FlatStore& store, uint64_t hash, Slice key,
                                AofOwnerContext* context, uint64_t group);
    bool record_bytes(AofRecordKind kind, uint8_t type, uint8_t encoding, Slice key,
                      int64_t expire_at_ms, uint64_t group, const uint8_t* payload,
                      uint64_t payload_len, const SnapshotTypeHooks* hooks,
                      SnapshotSaveCursor* cursor, AofOwnerContext* context);
    bool receipt(uint64_t client_id);
    bool emit(const uint8_t* bytes, uint64_t length, bool large, AofOwnerContext* context,
              uint64_t ticket);
    bool seal(uint32_t flags, AofOwnerContext* context);
    bool post_ready(AofOwnerContext& context);
    bool maybe_timestamp(int64_t now_ms, AofOwnerContext* context);
    std::unique_ptr<AofChunk> make_chunk(uint32_t flags = 0, uint64_t ticket = 0,
                                         uint64_t size = kAofChunkBytes);
    bool reserve_record(AofChunk& chunk, uint64_t bytes);
    bool group_emit(PendingGroup& group, const uint8_t* bytes, uint64_t length, bool large);
    bool group_seal(PendingGroup& group, uint32_t flags);
    bool record_group_bytes(PendingGroup& group, AofRecordKind kind, uint8_t type, uint8_t encoding,
                            Slice key, int64_t expire_at_ms, const SnapshotTypeHooks* hooks,
                            SnapshotSaveCursor* cursor, const uint8_t* raw = nullptr,
                            uint64_t raw_size = 0);
    bool record_group_object(Slice key, const KvObj* object);
    bool record_group_post_image_impl(FlatStore& store, uint64_t hash, Slice key, bool physical);
#if !TOMO_STRICT_BUILD
    bool unit_admit(uint64_t total, uint64_t& ticket, AofOwnerContext* context);
    std::unique_ptr<AofChunk> unit_detach(AofOwnerContext* context);
    bool unit_to_group(AofOwnerContext* context);
#endif
    // Not while something is staged behind a group: there the open frame has no turn of its own.
    const AofChunk* next_frame() const {
        return !ready_.empty() ? ready_.front() : staged_.empty() ? build_.get() : nullptr;
    }
    bool make_ready(std::unique_ptr<AofChunk> chunk);
    bool drop_quiet_group(const AofGroupDecision* group);
    void note_wait(AofChunk& frame) const;
    bool resolve_groups(uint64_t pass = 0);
    uint64_t staging_ticket(AofRecordKind kind, uint8_t type, Slice key) const;

    AofManager* manager_ = nullptr;
    int32_t sid_ = -1;
    uint32_t sequence_ = 0;
    int64_t timestamp_second_ = -1;
    std::unique_ptr<AofChunk> build_;
    storage::Line<AofChunk> ready_;  // for the writer, in order
    const AofGroupDecision* first_open_ =
        nullptr;  // of `staged_`: nothing leaves before it (resolve_groups)
    // For those who read this shard and log elsewhere (AofReads): the place behind the last frame of the last group
    // that has left the window, in the lower half. Zero: there was none yet.
    uint64_t newest_ = 0;
    static constexpr uint64_t kAnyGroup = uint64_t(1) << 32;
    std::deque<StagedItem> staged_;
    PendingGroup* active_group_ = nullptr;
    // The open unit's state is owner-thread-local (aof.cc): FlatStore, which holds this producer,
    // keeps its pinned size.
};

#if TOMO_STRICT_BUILD
inline constexpr uint64_t kAofUnitJoined = uint64_t{1} << 63;
#endif
inline constexpr uint8_t kAofUnitEndType = 0x55;  // a Timestamp-kind record that ends a unit

class AofManager {
public:
    AofManager() = default;
    ~AofManager();
    AofManager(const AofManager&) = delete;
    AofManager& operator=(const AofManager&) = delete;

    void init(Server& server, const Config& config, uint32_t nthreads, uint32_t nshards,
              uint32_t writer_tid, const AofReplayPlan* replay, bool runtime = false,
              const AofManifestData* discovered = nullptr);
    // Issuer-only operations. CONFIG may pump existing IO during
    // collection. Binding changes require every physical worker to be parked.
    bool runtime_enable(ThreadCtx& writer, Ring& ring, std::string& error);
    void runtime_pump(ThreadCtx& writer, Ring& ring);
    bool runtime_disable(ThreadCtx& writer, Ring& ring, std::string& error);
    void runtime_reset();
    void drain_for_producer(uint32_t producer, Ring& ring);
    bool bind_writer(ThreadCtx& writer, Ring& ring, std::string& error);
    void writer_shutdown(ThreadCtx& writer, Ring& ring);
    uint32_t writer_pass(ThreadCtx& writer, Ring& ring, bool drain_all = false);
    bool writer_runnable();
    bool shares_device_turn(uint32_t tid, Ring& ring) const {
        return writer_is(tid) && writer_ring_.load(std::memory_order_acquire) == &ring &&
               io_inflight_ != 0;
    }
    uint64_t writer_deadline_ms(uint64_t now) const;
    // The writer asks by the clock whether the thread that syncs its files is through.
    bool writer_asks() const;
    void on_io_complete(ThreadCtx& writer, Ring& ring, void* request, int result);
    bool post_chunk(uint32_t producer, std::unique_ptr<AofChunk>& chunk, Ring& producer_ring,
                    LoopSignals& signals);
    void /* TOMO_TOOL_BIND append_function_journal */ append_function_journal(Slice payload);
    void freeze_failed_owner(ThreadCtx& owner);
    // It rings the writer, who may be at rest.
    bool request_rewrite();
    bool start_offline_rewrite(ThreadCtx& writer, Ring& ring, std::string& error);
    // The cut of a rewrite, with all owners stopped: the old increment is written whole, and the log
    // stands behind it. No sync is made there or waited for. What needs one comes before the stop
    // (prepare_next) or after it (turn_pass).
    bool rewrite_mark(ThreadCtx& writer, Ring& ring, uint64_t snapshot_epoch, int64_t cut_ms,
                      std::string& error);
    // Behind the cut, until the log goes on in the next increment. The new base gets no name before that:
    // without the manifest that names both increments a restart could not say what a base beside them is.
    bool turning() const;
    // The new base has its name. Waiting: the manifest is on its way to the device, ask again.
    enum class RewriteEnd : uint8_t { Waiting, Done, Failed };
    RewriteEnd rewrite_complete(const std::string& base_path, uint64_t snapshot_epoch);
    void rewrite_abort();

    bool configured() const { return configured_; }
    // Recording can resume at a replacement cut while failed() still fences admission.
    bool recording() const { return recording_.load(std::memory_order_acquire); }
    bool writer_is(uint32_t tid) const { return configured_ && tid == writer_tid_; }
    uint32_t writer_tid() const { return configured_ ? writer_tid_ : UINT32_MAX; }
    AppendFsyncPolicy fsync_policy() const { return fsync_policy_.load(std::memory_order_acquire); }
    // Receipts keep the policy they were given under. Leaving always owes them one more sync.
    void set_fsync_policy(AppendFsyncPolicy policy);
    // Why CONFIG SET must not switch to `policy` now. Null: it may.
    const char* fsync_policy_conflict(AppendFsyncPolicy policy) const;
    bool timestamp_enabled() const { return timestamp_enabled_.load(std::memory_order_relaxed); }
    void set_timestamp_enabled(bool enabled) {
        timestamp_enabled_.store(enabled, std::memory_order_relaxed);
    }
    // One caller at a time (CONFIG). The version is odd while the pair is half written, and the
    // writer schedules nothing on a pair whose version moved.
    void set_auto_rewrite_config(uint32_t percentage, uint64_t min_size) {
        auto_rewrite_version_.fetch_add(1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        auto_rewrite_min_size_.store(min_size, std::memory_order_relaxed);
        auto_rewrite_percentage_.store(percentage, std::memory_order_release);
        auto_rewrite_version_.fetch_add(1, std::memory_order_release);
    }
    uint32_t auto_rewrite_percentage() const {
        return auto_rewrite_percentage_.load(std::memory_order_acquire);
    }
    uint64_t auto_rewrite_min_size() const {
        return auto_rewrite_min_size_.load(std::memory_order_relaxed);
    }
    bool failed() const { return failed_.load(std::memory_order_acquire); }
    uint64_t records_written() const { return records_written_.load(std::memory_order_relaxed); }
    uint64_t replayed_records() const { return replayed_records_.load(std::memory_order_relaxed); }
    uint64_t groups_committed() const { return groups_committed_.load(std::memory_order_relaxed); }
    uint64_t groups_skipped() const { return groups_skipped_.load(std::memory_order_relaxed); }
    uint64_t current_size() const { return current_size_.load(std::memory_order_relaxed); }
    uint64_t pending_chunks() const { return pending_chunks_.load(std::memory_order_acquire); }
    uint64_t posted_sequence() const { return posted_sequence_.load(std::memory_order_acquire); }
    bool local_ack(uint64_t client_id) const;
    // For a parked WAITAOF, on each pass of its IO. False: the writer will wake that IO.
    bool await_local_ack(uint64_t client_id, uint32_t io);
    bool attach_receipt(AofChunk& chunk, uint64_t client_id);
    void register_send_gate_wait(uint32_t tid);
    uint64_t fsyncs() const { return fsyncs_.load(std::memory_order_relaxed); }
    uint64_t send_gate_waits() const { return send_gate_waits_.load(std::memory_order_relaxed); }
    // Writer passes that had a ready GCMT in hand and held it back because a large record was open
    // on the physical stream. Non-zero proves the interleave window was entered and closed.
    uint64_t control_defers() const { return control_defers_.load(std::memory_order_relaxed); }
    bool rewrite_in_progress() const {
        return rewrite_in_progress_.load(std::memory_order_acquire);
    }
    bool rewrite_scheduled() const {
        return rewrite_requested_.load(std::memory_order_acquire) != RewriteRequest::None;
    }
    // After a live CONFIG SET appendonly yes, until the first rewrite has published its base and
    // increment durably: a restart still finds the older files, or none. WAITAOF credits nothing
    // meanwhile and a stop needs FORCE. Lock-free: the signal handler asks too.
    bool initial_rewrite_pending() const {
        return runtime_enabling_.load(std::memory_order_acquire) && !failed();
    }
    // Under appendfsync always the write replies of that time wait for the same event. An owner
    // that holds one cannot become quiet, so nothing that needs quiet owners may start.
    bool holding_replies() const;
    bool last_rewrite_ok() const { return last_rewrite_ok_.load(std::memory_order_relaxed); }
    uint64_t base_size() const { return base_size_.load(std::memory_order_relaxed); }
    uint64_t rewrite_base_size() const {
        return rewrite_base_size_.load(std::memory_order_relaxed);
    }
    uint64_t rewrite_requests() const { return rewrite_requests_.load(std::memory_order_relaxed); }
    uint64_t rewrite_completions() const {
        return rewrite_completions_.load(std::memory_order_relaxed);
    }
    uint64_t history_unlinks() const { return history_unlinks_.load(std::memory_order_relaxed); }
    uint64_t auto_rewrite_triggers() const {
        return auto_rewrite_triggers_.load(std::memory_order_relaxed);
    }
    uint64_t rewrite_failures() const { return rewrite_failures_.load(std::memory_order_relaxed); }
    uint32_t consecutive_rewrite_failures() const {
        return consecutive_rewrite_failures_.load(std::memory_order_relaxed);
    }
    uint64_t auto_rewrite_backoff_skips() const {
        return auto_rewrite_backoff_skips_.load(std::memory_order_relaxed);
    }
    void debug_stop_after_group_fragments(uint64_t count) {
        debug_stop_after_fragments_.store(count, std::memory_order_release);
    }
    void debug_rewrite_pause(AofRewriteDebugStage stage) {
        debug_rewrite_pause_.store(stage, std::memory_order_release);
    }

    void fail(const char* message, int error = 0);
    void ring_writer();
    bool deny_command(Op& op) const;
    void reply_write_error(Op& op, bool transaction = false) const;
    // The command ran, but the log closed before its records were proven to be in it. Success
    // would be a false promise, and MISCONF says that a command did not run.
    void reply_unsaved(Op& op) const;
    // The writer has taken every chunk this producer posted. An owner may hand its shards on only
    // then: the next owner posts through another channel, which the writer can visit first, and a
    // shard's frames would reach the file out of sequence. A closed log orders nothing any more.
    bool consumed(uint32_t producer) const {
        return !recording() || chunk_in_[producer].quiesced();
    }
    // The same fence for one shard while its owner keeps logging the others: a position taken
    // after the shard's last flush, and whether the writer has given it a place in the file.
    uint32_t posted_position(uint32_t producer) const {
        return recording() ? chunk_in_[producer].posted() : 0;
    }
    bool consumed_through(uint32_t producer, uint32_t position) const {
        return !recording() || chunk_in_[producer].finished(position);
    }
    // An IO thread waits until everything posted is written. The log can need that very thread: as
    // its writer, or as the owner of a part of a group whose marker waits for it. Both go on.
    bool wait_until_drained(ThreadCtx& self, uint32_t timeout_ms);
    // For an owner at the end of its pass: storage_io.h, rules 2 and 3. `line`: since when the oldest
    // frame that was refused waits, or zero. `unposted`: it has frames in no channel, for whatever reason.
    storage::Room room_wait(uint32_t producer, uint64_t line = 0, bool unposted = false);
    // Is there a reason to ask although no frame was left behind? This looks at the owner's own marks, and
    // at what was staged in all when it sealed its last frame. The clock is read only after a pass that has
    // posted nothing (`posted`: the place before it). So a log that keeps up costs some instructions.
    bool may_be_late(uint32_t producer, uint64_t posted) {
        ChunkChan& mine = chunk_in_[producer];
        const uint64_t staged = std::exchange(mine.staged_seen, 0);
        if (!staged && !mine.owed.any()) return false;
        const uint64_t now = mine.posted_place() != posted ? mine.posted_time : now_ns();
        return mine.owed.older(now, kAofOwedNs) ||
               staged > chunk_in_[writer_tid_].window.room(now, kAofOwedNs);
    }
    uint64_t posted_place(uint32_t producer) const { return chunk_in_[producer].posted_place(); }
    // How often an owner had to begin to wait, for want of memory or because the log was late.
    uint64_t holds(bool late) const;
    // Rule 4. An owner begins or ends to be held. True: it was the last one, ring those who wait.
    bool count_holder(bool begins) {
        std::atomic<uint32_t>& holders = chunk_in_[writer_tid_].holders;
        return begins ? (holders.fetch_add(1, std::memory_order_seq_cst), false)
                      : holders.fetch_sub(1, std::memory_order_seq_cst) == 1;
    }
    // Whether a new group (a write over several shards, EXEC) has to wait at this IO. While an owner is held it
    // waits as that owner does: until nobody is late by age, and what is staged fits into the memory and the
    // time again. But no longer than until as much is written as was staged when it came, or synced under
    // everysec while an owner is late by age. Then the groups that wait at this IO go, in one pass of it,
    // whoever is held. The next ones wait for what these have added. So none is passed for ever, and beyond
    // the budget there is at most what one round of them brings along. `pass`: the IO's count. `enter`: one of
    // them begins now. While no owner is held, which is the rule, this is one look at a line that nobody
    // writes.
    bool bars_groups(uint32_t io, uint64_t pass, bool enter = false) const {
        return configured_ && chunk_in_[writer_tid_].holders.load(std::memory_order_seq_cst) &&
               group_waits(io, pass, enter);
    }
    // The same for a command that logs from an IO thread, before it runs: the FUNCTION forms that
    // change the libraries. True: not now. It stays in its connection's input, and its IO asks again
    // in the next pass. Inside EXEC it goes with its transaction.
    bool holds_command();

    // An owner calls this before the first effect of a pass can be seen by another thread. The
    // records come later. `published` catches up when the pass has posted all of them.
    void open_receipts(uint32_t producer) {
        if (!configured_) return;
        ChunkChan& channel = chunk_in_[producer];
        const uint64_t opened = channel.buffered.load(std::memory_order_relaxed);
        if (opened == channel.published.load(std::memory_order_relaxed))
            channel.buffered.store(opened + 1, std::memory_order_release);
    }
    // Threads, as a set.
    struct Owners {
        static constexpr uint32_t kBits = 128;  // kMaxThreads, asserted in aof.cc
        uint64_t words[2] = {};
        static Owners all() { return {{~uint64_t{0}, ~uint64_t{0}}}; }
        void add(uint32_t tid) { words[tid >> 6] |= uint64_t{1} << (tid & 63); }
        void add(const Owners& more) {
            words[0] |= more.words[0];
            words[1] |= more.words[1];
        }
        void keep(const Owners& only) {
            words[0] &= only.words[0];
            words[1] &= only.words[1];
        }
        bool has(uint32_t tid) const { return words[tid >> 6] >> (tid & 63) & 1; }
        bool any() const { return words[0] | words[1]; }
    };
    // Finished work that waits for the log: a command that this owner completed (op), or what this
    // IO thread has for a client (up to the op id `end`). It waits for `owners`, whose data it
    // shows, to post what they had made visible, and then until the log covers what they have
    // posted (`sequence`). Each owner is looked at by itself: a script that keeps one busy holds
    // back only who read from it, and what one has logged holds back only who shows its data.
    struct Waiter {
        Client* client = nullptr;
        Op* op = nullptr;
        uint64_t end = 0;
        Owners owners;
        bool durable = false;   // promised under appendfsync always, whatever the policy is now
        uint64_t sequence = 0;  // grows as its owners post
    };
    using Waiters = std::vector<Waiter>;
    // The log covers whatever these owners have made visible, and everything up to `sequence`.
    bool covers(const Owners& owners, uint64_t sequence = 0) const;
    // A shard goes to another worker. Its new owner shows what the old one has logged, so from now
    // on every reply that shows data waits for what is posted by now. Before the new owner can be
    // seen: a reply that names it finds this.
    void note_owner_change() {
        if (configured_ && chunk_in_) share_cover(posted_sequence());
    }

    // THE reply rule (README, "AOF replies and recovery"). For what the reply of a write waits, and
    // the reply of a read that shows one:
    //   appendfsync always        both engines: until the log is synced that far
    //   appendfsync everysec, no  the strict engine: until it is written; the default engine: for
    //                             nothing, so a process crash can lose an acknowledged write
    // Both gates ask here: the owner that has completed a write (defer_completion), and the IO
    // thread whose reply shows data (gates_replies). No other reply waits for the log.
    enum class ReplyWait : uint8_t { Nothing, Written, Synced };
    ReplyWait reply_rule() const {
        if (fsync_policy() == AppendFsyncPolicy{})
            return ReplyWait::Synced;  // Always, see fsync_policy_
#if TOMO_STRICT_BUILD
        return ReplyWait::Written;
#else
        return ReplyWait::Nothing;
#endif
    }

    // Finished replies on their way out. One that shows data can show a write whose records a
    // crash would lose. Where the rule makes it wait, it leaves only when that is covered. A reply
    // that finishes later never joins an older one.
    bool gates_replies() const;
    // Every reply that shows data waits for the disk.
    bool syncs_replies() const {
        return configured_ && reply_rule() == ReplyWait::Synced && gates_replies();
    }
    bool holds_replies(uint32_t io) const {
        return !chunk_in_[io].replies.empty() || gates_replies();
    }
    // Takes `replies` over, unless the log closes, and looks at the owners again for older ones.
    void hold_replies(uint32_t io, Waiters& replies);
    bool replies_unposted(uint32_t io) const { return !chunk_in_[io].replies.unposted.empty(); }
    // The oldest ones, once covered. False: none are, and the writer will wake this IO. A closed
    // log covers nothing more, but a read promised nothing. `all`: AOF is being turned off with
    // everything synced.
    bool take_covered_replies(uint32_t io, Waiters& replies, bool all = false);
    // How far the IO pass under way may send per client, in the order in which it visits them.
    struct ReplyLimits {
        std::vector<std::pair<Client*, uint64_t>> replies;
        size_t next = 0;
        bool apply = false;  // only inside that pass
    };
    ReplyLimits& reply_limits(uint32_t io) { return chunk_in_[io].reply_limits; }

    // AOF-only completion batches. Done is the retirement capability: publishing it before
    // durability is unsafe even if a notification is delayed (IO may already be serving).
    // `participants`: who took part in a command that ran on several owners. Null: all of them, if
    // it can have been several. What `producer` did itself it posts before the completion moves on.
    bool defer_completion(uint32_t producer, Op& op, Client* client,
                          const Owners* participants = nullptr);
    bool completions_pending(uint32_t producer) const;
    uint32_t finish_completions(uint32_t producer, bool all_posted, void* context,
                                void (*notify)(void*, Client*));
    void worker_shutdown(uint32_t tid);
    class WorkerLifetime {
    public:
        WorkerLifetime(AofManager& manager, uint32_t tid) : manager_(manager), tid_(tid) {}
        ~WorkerLifetime() { manager_.worker_shutdown(tid_); }

    private:
        AofManager& manager_;
        uint32_t tid_;
    };
    struct PersistenceReport {
        bool enabled = false, recording = false, failed = false, drain_gave_up = false;
        uint64_t posted = 0, flushed = 0, durable = 0, refused = 0;
        uint64_t pending_chunks = 0, records_written = 0, producers_with_pending = 0;
        uint64_t producers_stopped = 0, producers_expected = 0, completions_pending = 0;
    };
    PersistenceReport persistence_report() const;  // after joins only
    void debug_ack_window(uint32_t producer, Ring& ring);
    void debug_arm_ack_window(uint32_t producer, Slice key);
    void note_buffered(int32_t sid);
#if TOMO_STRICT_BUILD
    // strict13aof: one commit-order slot from the post-sequence space (the reply gate's space).
    uint64_t reserve_order_slot() {
        return posted_sequence_.fetch_add(1, std::memory_order_acq_rel) + 1;
    }
#endif
    // Hands a group's marker to the writer, without waiting for room. False: the log has closed.
    bool post_marker(AofGroupDecision& group, std::unique_ptr<AofChunk> chunk,
                     AofOwnerContext& context);
    void nudge_writer(Ring& producer_ring);

private:
    friend struct BootRecovery;
    void adopt_manifest(const AofManifestData& manifest);
    bool seed_snapshot(const Config& config, int source, const SnapshotLoadPlan& snapshot,
                       std::string& error);
    friend struct PersistFixTest;
    friend class AofProducer;
    friend bool aof_commit_group(AofManager&, const std::shared_ptr<AofGroupDecision>&, uint64_t,
                                 AofOwnerContext&);
    friend void aof_abort_decided(AofManager&, const std::shared_ptr<AofGroupDecision>&, Ring&);
    friend bool aof_prepare_commit(AofManager&, const std::shared_ptr<AofGroupDecision>&,
                                   AofOwnerContext&);
    bool drop_quiet_group(const std::shared_ptr<AofGroupDecision>& group, uint32_t tid);
    friend std::shared_ptr<AofGroupDecision> aof_create_group(AofManager&,
                                                              const std::vector<uint32_t>&,
                                                              uint64_t);
    bool provision_storage();
    storage::Limits staging_limits(uint64_t staged) const;
    bool group_waits(uint32_t io, uint64_t pass, bool enter) const;
    void settle_to(uint64_t charge);
    enum class Hold : uint8_t { None, Memory, Late };
    bool staging_full();
    bool staged_for_long(uint64_t now) const;
    uint64_t to_write() const;
    uint64_t write_time() const;
    // What the policy owes a record of these: that it is in the file, or on the device.
    const std::atomic<uint64_t>& covered(const storage::Owed& owed) const;
    void cut_sync(AofIoRequest& sync);
    void prove_sync(const AofIoRequest& sync);
    bool fund(AofChunk& chunk, uint64_t bytes);
    struct Frontier {
        uint64_t sequence = 0;
        bool durable = false;
    };
    struct WaitQueue {
        Waiters unposted;                     // some owner has not posted yet
        uint64_t opened[Owners::kBits] = {};  // what those owners had open when we last looked
        Waiters ready;                        // the log covered these when their owners had posted
        struct Posted {
            Frontier target;
            Waiters waiters;
        };
        std::deque<Posted> posted;  // the log does not cover it yet, in the order in which it will
        bool empty() const { return unposted.empty() && ready.empty() && posted.empty(); }
    };
    void settle(WaitQueue& queue, Waiters& fresh, uint64_t least);
    bool covered(uint32_t producer, const WaitQueue& queue);
    bool reached(const Frontier& target) const;
    void share_cover(uint64_t sequence);
    void owe_sync(uint64_t sequence);
    void withdraw_reply(Op& op) const;
    struct ChunkChan : storage::Channel<AofChunk, kAofChunkBytes> {
        // Owner-private until stopped. Lives with the already optional channel allocation;
        // no locked object (including AofManager/Server) grows and AOF-off allocates nothing.
        Waiters pending, reusable;
        WaitQueue completions;
        // This thread's IO half.
        WaitQueue replies;
        ReplyLimits reply_limits;
        // For its groups (bars_groups): what has to be settled before they go, and the pass in which they do.
        uint64_t group_target = 0, group_pass = UINT64_MAX;
        uint64_t refused = 0;
        bool pending_at_stop = false;
        bool drain_gave_up = false;
        std::atomic<uint64_t> buffered{0}, published{0};
        // How far the log must reach to hold what this producer has posted, with the markers of the
        // groups its fragments belong to. Stored before the `published` that vouches for it.
        std::atomic<uint64_t> cover{0};
        std::atomic<bool> execution_stopped{false};
        std::atomic<bool> stopped{false};
        // Rule 3 in time (storage_io.h), and why this owner is held.
        storage::Owed owed;
        uint64_t staged_seen = 0;  // what was staged in all when this owner sealed its last frame
        Hold held = Hold::None;
        bool aged = false;  // its oldest record is late
        std::atomic<uint64_t> held_memory{0}, held_late{0};
        const char* debug_window = nullptr;
        bool debug_armed = false;
        // Only the elected writer's slot uses these cold fields. Keeping the
        // pending cut here preserves AofManager/Server layout and AOF-off storage.
        uint64_t rewrite_epoch = 0, rewrite_commit = 0;
        bool sealing_on_writer = false;
        std::mutex function_journal_mu;
        std::list<std::unique_ptr<AofChunk>> function_journal;
        // FUNCTION records come from any IO thread, one behind the other under the mutex: a producer
        // like the owners, whose places are counted here.
        storage::Owed journal;
        uint64_t journal_place = 0;
        // Something is in the file that no sync has begun to prove for the owners, and whether one that
        // does is under way (cut_sync). How often the file's whole prefix has grown.
        bool unsynced = false, proving = false;
        uint64_t credits = 0;
        bool cutting =
            false;  // the owners are stopped: take what is there, and leave every sync alone
        // How many owners are held, and how many for the age of a record: read for every group, and it
        // changes hardly ever. Then all charges
        // (storage::Account) that the log has written, and those that it has settled: written too, or synced
        // under everysec, up to the `cut` of the last sync.
        alignas(64) std::atomic<uint32_t> holders{0}, aged_owners{0};
        alignas(64) std::atomic<uint64_t> written_charge{0}, settled{0};
        uint64_t charge_cut = 0;
        uint64_t idle_ns =
            0;  // how long its worker had slept when a write came back (LogWindow::away)
        uint64_t backlog =
            0;  // of the same, what was staged when the log went on after its turn (sync_due)
        int64_t backlog_end = 0;
        storage::LogWindow window;
        storage::Limits limits{};
        std::shared_ptr<storage::Account> account;
        // The writer's slot: the same as `cover` for what every worker can show. A shard that has
        // changed its owner, the database map, the function libraries.
        std::atomic<uint64_t> shared_cover{0};
        uint64_t deadline = UINT64_MAX;
        uint32_t control_visits = 0;
        bool data_first = false;
        int32_t large_sid = -1;
        // What is left of the long record whose first frames are in the file or on their way
        // there: the writer holds the large token until its last frame is staged (drain_train).
        std::unique_ptr<AofChunk> train;
        uint64_t train_place = 0, train_aside = 0;  // of the unit, for its last frame
        // What a shard logs behind a group stands on it: such a record is a picture of its key, and the group's
        // change is in it. So it comes behind the group's marker in the file, or a crash could take the group
        // and leave the picture. The writer keeps the frames of a shard back, in their order, from the
        // group's last fragment until the marker has its place (docs/design/persistence.md).
        struct Lane {
            // What a decision needs is here, and not in the frame: that has come from another core.
            struct Waiting {
                std::unique_ptr<AofChunk> unit;
                const AofGroupDecision* group;
                uint64_t charge;
            };
            const AofGroupDecision* open =
                nullptr;                // whose marker is not there yet. Its chunk keeps it alive
            std::vector<Waiting> line;  // in their order, from `next` on
            size_t next = 0;
            bool empty() const { return next == line.size(); }
            void push(Waiting&& waiting) {
                // What has gone makes room before the line grows, if that is half of it.
                if (line.size() == line.capacity() && next && next >= line.size() / 2) {
                    line.erase(line.begin(), line.begin() + static_cast<ptrdiff_t>(next));
                    next = 0;
                }
                line.push_back(std::move(waiting));
            }
            Waiting pop() {
                Waiting waiting = std::move(line[next++]);
                if (empty()) {
                    line.clear();
                    next = 0;
                }
                return waiting;
            }
            int32_t next_free = -1;
            bool listed = false;
            uint32_t settled =
                0;  // behind the last frame of the last group whose marker has its place
            std::vector<std::shared_ptr<AofGroupDecision>>
                followers;  // groups that wait for that to go on
        };
        std::vector<Lane> lanes;                  // of each shard
        int32_t free_first = -1, free_last = -1;  // the lanes whose first frame can go
        // So many frames can still be kept back in this pass: as many as one write holds. The others stay in their
        // channels, or all that the log is behind with would be fetched here to get cold again.
        uint32_t may_wait = 0;
        uint32_t steps = 0;  // of this pass (time_is_up)
        // For the age of a record (storage::Owed): how far a channel's frames are in the file without a gap.
        struct Taken {
            struct Unit {
                uint64_t begin;  // the place before it
                bool written;
            };
            std::deque<Unit> units;  // from the first one that waits here, or has waited
            uint64_t before = 0;     // how many have left the front
            uint64_t high = 0;       // the furthest place that is in the file
        };
        std::vector<Taken> taken;  // of each producer
        std::atomic<bool> lost{
            false};  // a group has aborted for which a marker waits (aof_abort_decided)
        // What the frames that wait here are charged. It is staged, but nothing that the log could write now: it
        // waits for an owner, and says nothing about the pace of the log. The writer counts for itself, and says it
        // once in each pass: all owners read it.
        uint64_t kept_back = 0;
        std::atomic<uint64_t> aside{0};
        // How far the log must reach for what each connection has written, for WAITAOF. Every frame
        // notes that twice, so each worker has a table of its own (receipts_of) and the one who
        // asks looks into all of them. A connection that is in none waits for nothing but `floor`:
        // an entry goes when the log is durable that far, or, if nothing gets durable
        // (appendfsync no), when the table would grow, and leaves its position there.
        std::mutex receipt_mu;
        struct Receipt {
            uint64_t sequence = 0, buffered = 0;
        };
        std::unordered_map<uint64_t, Receipt> client_sequences;
        uint64_t receipt_floor = 0;
    };
    static constexpr uint32_t kJournal = UINT32_MAX;  // AofChunk::producer
    storage::Owed& ledger(uint32_t producer) {
        return producer == kJournal ? chunk_in_[writer_tid_].journal : chunk_in_[producer].owed;
    }
    ChunkChan& receipts_of(const AofChunk* chunk, uint64_t client_id) {
        // Shards are dealt out to the workers in turn, so this is the table of the shard's own worker,
        // or after a move one that few others use. Both notes of a frame come to the same one.
        const uint64_t home = chunk && chunk->sid >= 0 ? uint64_t(chunk->sid) : client_id;
        return chunk_in_[home % nthreads_];
    }
    void note_client_sequence(const AofChunk* chunk, uint64_t client_id, uint64_t sequence);
    bool producers_stopped() const;
    using OpenStreamToken = AofStreamOwner::OpenToken;
    using LargeStreamToken = AofStreamOwner::LargeToken;
    void fail_io(const char* message, int error, uint64_t safe_offset);
    void frame_failed(const char* message, int error, uint64_t safe_offset);
    void repair_if_idle();
    void drop_staged_write(const char* message, int error);
    void credit_written_prefix();
    void landed(storage::Ticket& ticket, bool ok, bool complete = true);
    void retire_failed_writes();
    bool service_ring(ThreadCtx& writer, Ring& ring, int entered);
    bool drain_prefix(ThreadCtx& writer, Ring& ring, bool owners_live);
    bool write_header_normal();
    bool write_header_uring(ThreadCtx& writer, Ring& ring, int fd, uint64_t& offset);
    bool write_batch_normal(AofIoRequest& request);
    bool writer_full() const;
    // The syscall engine has given its write to another thread (maybe_sync). One at a time.
    bool write_aside() const { return io_inflight_ > fsync_inflight_; }
    bool prepare_group_commit(const OpenStreamToken& stream, AofChunk& chunk);
    bool stage_frame(std::unique_ptr<AofChunk>&& chunk);
    bool stage_commit(const OpenStreamToken& stream, std::unique_ptr<AofChunk>&& chunk);
    bool mark_post_written(uint64_t sequence);
#if TOMO_STRICT_BUILD
    bool mark_slots_written(const AofChunk& chunk);
    bool write_order_origin(ThreadCtx& writer, Ring& ring, int fd, uint64_t origin,
                            uint64_t& offset);
#endif
    uint32_t maybe_sync(ThreadCtx& writer, Ring& ring, io_uring_sqe* last_write);
    void wake_gate_waiters(ThreadCtx& writer, Ring& ring);
    bool group_dependencies_ready(const AofGroupDecision& group) const;
    bool comes_first(const AofGroupDecision& other, const AofGroupDecision& group) const;
    bool stream_settled(uint32_t sid, uint32_t until) const;
    bool follow(const std::shared_ptr<AofGroupDecision>& group);
    bool note_group_fragment(AofGroupDecision& group, uint32_t sid, uint32_t sequence);
    void note_control_deferral(const LargeStreamToken& stream);
    uint32_t drain_pending_commits(const OpenStreamToken& stream, uint32_t& budget, Ring& ring,
                                   io_uring_sqe*& last_write);
    bool place_unit(std::unique_ptr<AofChunk> unit);
    bool place_frame(std::unique_ptr<AofChunk> frame);
    bool set_aside(ChunkChan::Lane& lane, std::unique_ptr<AofChunk> unit, uint64_t begin);
    bool drain_lanes(uint32_t& budget, uint32_t& consumed);
    void settle_group(AofGroupDecision& group);
    void bring_back(AofGroupDecision& group);
    void ask_followers(std::vector<std::shared_ptr<AofGroupDecision>>& followers);
    bool place_ready(uint32_t& budget, uint32_t& consumed, Ring& ring, io_uring_sqe*& last_write);
    bool time_is_up() {
        // A look at the clock costs a quarter of placing a frame, however large that is. So one comes with the first
        // step of a pass, and then with every eighth: a pass ends seven frames late at most, that is a microsecond.
        ChunkChan& state = chunk_in_[writer_tid_];
        return !(state.steps++ % 8) && now_ns() >= state.deadline;
    }
    void note_written(const AofChunk& chunk);
    void clear_lanes();
    bool drain_producer(uint32_t producer, uint32_t& budget, uint32_t& consumed, Ring& ring,
                        io_uring_sqe*& last_write);
    bool drain_train(uint32_t& budget, uint32_t& consumed);
    uint32_t pump_io_completions(ThreadCtx& writer, Ring& ring);
    bool wait_control_write(ThreadCtx& writer, Ring& ring, int fd, const uint8_t* bytes,
                            size_t length, uint64_t& offset);
    bool wait_control_sync(ThreadCtx& writer, Ring& ring, int fd);
    void discard_chunks();
    // Unpublished: nothing on disk changed. Uncertain: the new manifest is in place, but its
    // directory sync failed (errno says why), so a crash may bring back the old one. Whatever
    // either of them names must stay.
    enum class ManifestWrite : uint8_t { Unpublished, Uncertain, Durable };
    ManifestWrite persist_manifest(const std::string& base_name, uint64_t base_sequence,
                                   uint64_t base_epoch, uint64_t base_commit,
                                   uint64_t persisted_base_size,
                                   uint64_t persisted_rewrite_base_size,
                                   const std::vector<std::pair<uint64_t, std::string>>& increments,
                                   const std::vector<std::vector<uint32_t>>& increment_starts,
                                   std::string& error);
    static ManifestWrite write_manifest(const std::string& directory, const std::string& path,
                                        const std::string& temp, const std::string& contents,
                                        std::string& error);
    // Outside the manager, whose layout is pinned, and there without a log too. Only the writer of the
    // rewrite touches them.
    struct Filing;
    struct NextFile;
    struct Ending;
    static std::unique_ptr<NextFile> next_;
    static std::unique_ptr<Ending> ending_;
    RewriteEnd prepare_next(bool synced, std::string& error);
    void drop_next();
    bool open_next(ThreadCtx& writer, Ring& ring, uint64_t origin);
    void enter_next(bool replacing);
    void prove_all();
    bool turn_runnable() const;
    bool filing_under_way() const;
    bool rewrite_waits(uint64_t now) const;
    uint32_t turn_pass(ThreadCtx& writer, Ring& ring);
    void finish_turn(ThreadCtx& writer, Ring& ring);
    std::string manifest_text(const std::string& base_name, uint64_t base_sequence,
                              uint64_t base_epoch, uint64_t base_commit,
                              uint64_t persisted_base_size, uint64_t persisted_rewrite_base_size,
                              const std::vector<std::pair<uint64_t, std::string>>& increments,
                              const std::vector<std::vector<uint32_t>>& increment_starts) const;
    std::string manifest_temp() const;
    bool retired(const std::string& name) const;
    void retire(const std::string& name);
    void maybe_start_rewrite(ThreadCtx& writer, Ring& ring, bool replacing = false);
    void maybe_schedule_auto_rewrite();
    void recover(ThreadCtx& writer, Ring& ring);
    void begin_replacement();
    bool finish_replacement();
    void maybe_pause_rewrite(AofRewriteDebugStage stage);
    bool quarantine_unreferenced_files(std::string& error);
    // An automatic attempt (growth, or the retry of a live enable) respects the backoff. One that
    // was asked for does not.
    enum class RewriteRequest : uint8_t { None, Automatic, Manual };

    bool configured_ = false;
    bool routing_upgrade_ = false;
    // Existing alignment space before server_. The writer clears it, any producer's fail() reads it.
    std::atomic<bool> runtime_enabling_{false};
    PersistIoEngine engine_;
    Server* server_ = nullptr;
    uint32_t nthreads_ = 0;
    uint32_t nshards_ = 0;
    uint32_t writer_tid_ = UINT32_MAX;
    std::unique_ptr<ChunkChan[]> chunk_in_;
    NotifyMask chunk_notify_;
    std::atomic<Ring*> writer_ring_{nullptr};
    std::atomic<bool> recording_{false};
    std::atomic<bool> failed_{false};
    std::atomic<bool> writer_ready_{false};
    std::atomic<int> last_write_errno_{0};  // existing alignment bytes; published before failed_
    std::atomic<uint64_t> pending_chunks_{0};
    std::atomic<uint64_t> posted_sequence_{0};
    std::atomic<uint64_t> written_sequence_{0};
    std::atomic<uint64_t> auto_rewrite_version_{0};  // see set_auto_rewrite_config
    std::atomic<uint64_t> durable_sequence_{0};
    std::atomic<uint64_t> records_written_{0};
    std::atomic<uint64_t> replayed_records_{0};
    std::atomic<uint64_t> groups_committed_{0};
    std::atomic<uint64_t> groups_skipped_{0};
    std::atomic<uint64_t> current_size_{0};
    std::atomic<uint64_t> fsyncs_{0};
    std::atomic<uint64_t> send_gate_waits_{0};
    std::atomic<uint64_t> control_defers_{0};
    std::atomic<RewriteRequest> rewrite_requested_{RewriteRequest::None};
    std::atomic<bool> rewrite_in_progress_{false};
    std::atomic<bool> last_rewrite_ok_{true};
    std::atomic<uint64_t> base_size_{0};
    std::atomic<uint64_t> rewrite_base_size_{0};
    std::atomic<uint64_t> rewrite_requests_{0};
    std::atomic<uint64_t> rewrite_completions_{0};
    std::atomic<uint64_t> history_unlinks_{0};
    std::atomic<uint64_t> auto_rewrite_triggers_{0};
    std::atomic<uint64_t> rewrite_failures_{0};
    std::atomic<uint32_t> consecutive_rewrite_failures_{0};
    std::atomic<uint64_t> auto_rewrite_backoff_skips_{0};
    std::atomic<int64_t> next_rewrite_retry_ms_{0};
    std::atomic<uint32_t> auto_rewrite_percentage_{100};
    std::atomic<uint64_t> auto_rewrite_min_size_{64ull * 1024 * 1024};
    std::atomic<bool> timestamp_enabled_{false};
    // Value-initialised (= Always, the strictest policy; the enum is opaque here) until init()
    // latches the configured one. Every reader is gated behind recording(), so this only makes
    // an otherwise indeterminate byte determinate.
    std::atomic<AppendFsyncPolicy> fsync_policy_{};
    std::atomic<uint64_t> debug_stop_after_fragments_{0};
    std::atomic<AofRewriteDebugStage> debug_rewrite_pause_{AofRewriteDebugStage::None};
    std::string directory_path_;
    std::string appendfilename_;
    std::string manifest_path_;
    std::string file_path_;
    std::string last_error_;
    int fd_ = -1;
    // The increment that a live enable has left (enter_next) while syncs of it were under way, and how many those are.
    // The kernel gives a sync that is linked to a write its file only when the write has ended. Closed then, the
    // descriptor would fail it, and with it the log. So the last of these syncs closes it.
    int left_fd_ = -1;
    uint32_t left_syncs_ = 0;
    void close_left();
    uint64_t file_offset_ = 0;
    uint64_t last_good_offset_ = 0;
    uint64_t failed_write_offset_ = UINT64_MAX;
    AofStreamOwner stream_owner_;
    uint32_t writer_cursor_ = 0;
    uint32_t io_inflight_ = 0;
    uint32_t fsync_inflight_ = 0;
    bool everysec_fsync_inflight_ = false;
    int64_t last_fsync_ms_ = 0;
    int64_t sync_due() const;
    std::vector<uint32_t> next_sequence_;
    storage::Ahead written_out_of_order_;
    // The markers that miss a fragment. The last one brings its marker back to pending_commits_, so nobody
    // looks for those that can go.
    std::list<std::unique_ptr<AofChunk>> waiting_commits_;
    uint64_t former_ahead_ = 0;  // keeps the pinned layout
    void revisit_markers();
    // Data writes of this increment in file order, from submission until their bytes belong to the
    // written prefix. Completions arrive in the device's order.
    std::vector<AofIoRequest*> writes_;
    // Where the writer's own first failure left the file, and what failed after the transition.
    std::atomic<uint64_t> failed_generation_{0};
    std::atomic<uint64_t> failed_offset_{UINT64_MAX};
    std::atomic<uint32_t> secondary_failures_{0};
    std::atomic<bool> ring_lost_{
        false};               // no completion will arrive; the kernel may still own requests
    bool replacing_ = false;  // writer only, latched before starting the snapshot
    bool unpublished_increment_ = false;  // current increment cannot be named by either manifest
    std::atomic<uint64_t> owed_sync_{0};  // sync up to here although the policy asks for none
    // Former reserved words. No separate allocation, no change to the writer's live offsets.
    struct Recovery {
        std::mutex mutex;
        uint64_t cut = 0;      // last slot replaced by the live snapshot
        uint64_t refused = 0;  // old owners' refused posts pending a durable replacement
    } recovery_;
    static_assert(sizeof(Recovery) == 7 * sizeof(uint64_t));
    AofIoRequest* current_uring_write_ = nullptr;
    bool short_sync_needed_ = false;
    NotifyMask gate_waiters_;
    // Constant work per deferred decision. Moving the FUNCTION FIFO to
    // the writer takes one splice, including on a stalled device.
    struct Commits : std::list<std::unique_ptr<AofChunk>> {
        // Keep indexed inspection for the writer's allocation-failure witness.
        const auto& operator[](size_t index) const { return *std::next(begin(), index); }
    };
    static_assert(sizeof(Commits) == sizeof(std::vector<std::unique_ptr<AofChunk>>));
    Commits pending_commits_;  // of the markers those that can go, or that nobody has looked at
    std::string base_name_;
    uint64_t base_sequence_ = 0;
    uint64_t base_epoch_ = 0;
    uint64_t base_commit_ = 0;
    uint64_t active_incr_sequence_ = 1;
    uint64_t rewrite_target_sequence_ = 0;
    std::string rewrite_base_name_;
    std::vector<std::pair<uint64_t, std::string>> increments_;
    std::vector<std::vector<uint32_t>> increment_starts_;
    // Files the next durable manifest makes obsolete. Until then a crash may still need them.
    std::vector<std::string> rewrite_history_;
    bool backoff_reported_ = false;
    int64_t looked_ms_ = 0;  // when the writer's last pass began
};

std::string aof_directory_path(const Config& config);
std::string aof_file_path(const Config& config);
std::unique_ptr<AofReplayPlan> aof_read_plan(
    const char* path, uint32_t expected_shards, bool truncate_tail, bool& exists,
    std::string& warning, std::string& error,
    const std::vector<uint32_t>* initial_sequences = nullptr, BootRecovery* boot = nullptr);
bool aof_load_owned(const AofReplayPlan& plan, Server& server, ThreadCtx& owner,
                    std::string& error);
// DEBUG LOADAOF replays each stream twice, first into a private shard of its owner. Neither replay
// publishes libraries or a database map: the loader applies the final ones itself, once.
struct AofReload {
    Shard& owner;            // the live shard, whose geometry a private one borrows
    uint8_t* map = nullptr;  // shard 0 stores the stream's last database map here
};
bool aof_load_shard(const AofReplayPlan& plan, Server& server, Shard& shard, std::string& error,
                    const AofReload* reload = nullptr);
bool aof_read_recovery(const Config& config, uint32_t expected_shards,
                       std::unique_ptr<SnapshotLoadPlan>& base,
                       std::vector<std::unique_ptr<AofReplayPlan>>& increments,
                       std::string& warning, std::string& error, BootRecovery* boot = nullptr);

bool aof_record_local_op(Shard& shard, Op& op, AofOwnerContext& context);

std::shared_ptr<AofGroupDecision> aof_create_group(AofManager& manager,
                                                   const std::vector<uint32_t>& participants,
                                                   uint64_t client_id = 0);
void aof_abort_group(const std::shared_ptr<AofGroupDecision>& group);
// Before the ticket of a group over several shards is drawn. From its decision on others can see it, and it is a few
// instructions later that the log hears of the ticket.
inline void aof_deciding(const std::shared_ptr<AofGroupDecision>& group) {
    if (group) group->deciding.store(true, std::memory_order_relaxed);
}
// The decision was lost to another one. A marker can wait to hear that.
void aof_abort_decided(AofManager& manager, const std::shared_ptr<AofGroupDecision>& group,
                       Ring& ring);

// A command that reads in one shard and logs in another (COPY, a STORE form, a script, EXEC with one of these) stands
// on the groups that it has seen there. The owner of a shard that logs nothing for the command notes the groups in its
// window; who commits the command gives them all to its group. The strict engine needs none of this: recovery takes
// its records in commit order as far as there is no gap.
class AofReads {
    struct Note {
        std::vector<std::shared_ptr<AofGroupDecision>> groups;
        uint32_t shard;
        uint64_t until;  // AofProducer::groups_until
        Note* next = nullptr;
    };
    std::atomic<Note*> notes_{nullptr};

public:
    AofReads() = default;
    AofReads(const AofReads&) = delete;
    AofReads& operator=(const AofReads&) = delete;
    ~AofReads() {
        if (notes_.load(std::memory_order_relaxed)) give(nullptr);
    }
    // Any owner, right after it has read.
    void note(AofManager& manager, AofProducer& shard);
    // Who commits, after all of them.
    void give_to(AofGroupDecision& group) {
        if (__builtin_expect(notes_.load(std::memory_order_acquire) != nullptr, false))
            give(&group);
    }
    void give(AofGroupDecision* group);
};
bool aof_commit_group(AofManager& manager, const std::shared_ptr<AofGroupDecision>& group,
                      uint64_t ticket, AofOwnerContext& context);
#if TOMO_STRICT_BUILD
// strict13aof: reserve the group's GCMT (its commit-order slot) before its decision can become
// visible. The writer then writes the GCMT once the ticket and every fragment are written, or a
// GroupAbort record as soon as the group aborts. aof_commit_group later only stores the ticket.
bool aof_prepare_commit(AofManager& manager, const std::shared_ptr<AofGroupDecision>& group,
                        AofOwnerContext& context);
// Abort after aof_prepare_commit: the abort record needs a writer pass that no fragment will cause.
void aof_abort_prepared(AofManager& manager, const std::shared_ptr<AofGroupDecision>& group,
                        Ring& ring);
#endif

}  // namespace tomo
