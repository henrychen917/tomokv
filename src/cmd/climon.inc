// Owns the CLIENT/MONITOR/TRACKING members of IoLoop. Included inside the class in
// core/io_loop.h; definitions are in climon.cc, tracking.cc and clientcompat.cc, compiled in both database
// namespaces. Connection pointers and catalogs belong to the connection's IO owner and
// move together at the migration commit. Cross-IO messages carry connection IDs.
// clientcompat.cc defines tracking_ack_enable, tracking_prepare_multi, tracking_finish_multi
// and tracking_retire_exec_read. Bodies stay out of line in these cold translation units so
// CLIENT/MONITOR/TRACKING work cannot perturb hot parse/dispatch code in the IO translation units.
//
// parse_and_dispatch shares the notification-armed branch with these features:
// srv_->climon_armed() folds into notify_armed_ once per IO batch. The per-operation hook,
// climon_armed_gate, runs out of line only behind that branch. Command hooks run on their
// own paths: climon_reset_client for RESET and CLIENT/MONITOR via pubsub_start_command.
// Pending MONITOR records keep the
// private refresh bit armed until their ROB entries retire.

enum class ClimonStartResult : uint8_t { NotHandled, Sync, Async };
// Fence: a CLIENT PAUSE or an ACL change. Its reply is in the slot already and leaves when every
// IO has answered (climon_fence_owe).
enum class ClimonPendingKind : uint8_t { ClientList, ClientKill, ClientUnblock, Fence };
// Commands in flight: a connection of this IO and the ROB number of one of its commands.
using ClimonCommands = std::vector<std::pair<Client*, uint64_t>>;
// Private cache invalidation bit: the per-batch comparison keeps
// servicing pending monitor records until their ROB entries retire. It is
// never published in Server's feature mask or read by an unarmed operation.
static constexpr uint32_t kClimonRefreshPending = 1u << 31;

// Connection-IO scatter continuation for CLIENT catalog commands. Owns collected text
// and counts, borrows client and its published ROB slot until every remote result arrives.
// Mailbox handoff orders result visibility; the owner release-stores completion and erases
// this entry. Allocation recovery is not supplied by the record itself.
struct ClimonPending {
    ClimonPendingKind kind = ClimonPendingKind::ClientList;
    Client* client = nullptr;
    uint64_t op_id = 0;
    uint32_t remaining = 0;
    uint64_t count = 0;
    bool old_form = false;
    std::string body;
};

// CLIENT REPLY modes, matching redis semantics: ON restores replies, OFF suppresses until ON,
// SKIP suppresses exactly the NEXT command's reply (and not its own).
enum : uint8_t {
    kClimonReplyOn = 0,
    kClimonReplyOff = 1,
    kClimonReplySkipNext = 2,
    kClimonReplySkipNow = 3
};

// Per-connection lane state. Deliberately NOT in Client: Client is footprint-locked at 1984
// bytes and its io-hot head is layout-tuned, and an entry is created only for a connection
// that actually uses one of these features. An idle server holds an empty map.
using TrackKeyHash = BytesHash;
struct TrackingPending;
// key -> this IO's clients with a read of it in flight, as a list through TrackingPending.
using WaitingKeys =
    std::unordered_map<std::string, TrackingPending*, TrackKeyHash, std::equal_to<>>;
// One client's claim on one key, from the dispatch of its first read in flight to the retirement
// of the last. Owned by ClimonConn::tracking_pending, whose key is a view of key->first.
// invalidated: the newest change noted meanwhile that the client has to hear of. delivered: the
// newest one it was told. own: its own newest write that NOLOOP keeps from it.
struct TrackingPending {
    WaitingKeys::value_type* key;
    uint64_t client;
    TrackingPending* previous = nullptr;
    TrackingPending* next = nullptr;
    uint64_t receipt = 0;  // the last receipt that claimed it: a repeated key claims once
    uint32_t reads = 0;    // receipts that hold it
    uint32_t frames = 0;   // invalidations sent meanwhile that follow the replies of these reads
    uint64_t invalidated = 0;
    uint64_t delivered = 0;
    uint64_t own = 0;
    void told(uint64_t stamp, bool behind) {
        delivered = std::max(delivered, stamp);
        frames += behind;
    }
};
// One key a client may have cached. stamp: every change after it is announced. own: the client's
// own NOLOOP writes up to it can be older than the read, so they leave the entry standing.
struct TrackingEnrollment {
    uint64_t stamp;
    uint64_t own;
};
// Receipt of one tracked read, owned by ClimonConn::tracking_reads and reached by the owners
// through op.spec, for which it stands in: a copy of the command's row, never Op padding.
// original is the borrowed registry row. The executing owner of a shard writes that shard's cell;
// the IO reads the cells after the command's completion. A receipt outlives every hook:
// cancellation only marks it, and retirement frees it.
// It holds cells for the shards of its own keys only, so its size follows the command and not
// the server. Keys and cells lie behind the object in one allocation.
struct TrackingRead : CommandSpec {
    struct Key {
        TrackingPending* pending;  // valid until canceled
        uint64_t stamp;            // EXEC children: the certificate of this key alone
        uint32_t cell;
        uint32_t frames;  // of its claim, at the dispatch
        std::string_view name() const { return pending->key->first; }
    };
    struct Cell {
        uint32_t shard;
        uint64_t observed;  // UINT64_MAX: this shard certified nothing
        uint64_t woken;     // stream reads: the wake probe that captured a parked XREAD's reply
    };
    // An invalidation that is sent before the dispatch goes out before the reply. So a command that
    // had to wait after its registration counts the frames again whenever it is tried.
    void count_frames() {
        for (Key& key : keys)
            if (!canceled) key.frames = key.pending->frames;
    }
    const CommandSpec* original;
    uint64_t dispatch_stamp;
    uint64_t dispatch_epoch;
    std::span<Key> keys;
    std::span<Cell> cells;  // sorted by shard, each shard once
    // Script commands only: per declared key, set when a read-only command the script ran
    // read it. Only those keys enroll (Redis tracks the script's reads, not its arguments).
    std::vector<uint64_t> script_reads;
    std::map<std::string, size_t, std::less<>> script_keys;
    uint64_t unit = 0;  // position among the children of its EXEC
    bool stream = false;
    bool exec_child = false;
    bool canceled = false;
    bool canceled_early = false;  // and the word of that went out in front of the reply
    // Dispatched behind a write of its own connection: such a write can carry the newer stamp.
    bool after_write = false;

    static std::unique_ptr<TrackingRead> make(const CommandSpec* spec, uint64_t stamp,
                                              uint64_t epoch, size_t keys) {
        return std::unique_ptr<TrackingRead>(new (keys) TrackingRead(spec, stamp, epoch));
    }
    static void operator delete(void* p) { ::operator delete(p); }
    static void operator delete(void* p, size_t) { ::operator delete(p); }
    // Cells follow the last key, once the number of keys is known.
    void place_cells() {
        cells = {reinterpret_cast<Cell*>(keys.data() + keys.size()), keys.size()};
    }
    Cell* cell(uint32_t shard) {
        const auto at = std::ranges::lower_bound(cells, shard, {}, &Cell::shard);
        return at != cells.end() && at->shard == shard ? &*at : nullptr;
    }

private:
    static void* operator new(size_t size, size_t keys) {
        static_assert(alignof(Key) <= alignof(CommandSpec) && alignof(Cell) <= alignof(Key));
        return ::operator new(size + keys * (sizeof(Key) + sizeof(Cell)));
    }
    TrackingRead(const CommandSpec* spec, uint64_t stamp, uint64_t epoch)
        : CommandSpec(*spec),
          original(spec),
          dispatch_stamp(stamp),
          dispatch_epoch(epoch),
          keys(reinterpret_cast<Key*>(this + 1), 0) {}
};
// Connection-IO feature state allocated only when needed, outside the fixed Client layout.
// Owns tracking receipts, enrollment/broadcast tables, and pending MONITOR lines; client
// is borrowed. Migrate all tables in the connection ownership critical section. Executor
// observations are consumed at retirement, not by concurrent map access. Pending records
// can keep the state non-idle after a feature is disabled; allocation recovery belongs
// to callers and is not established by this aggregate.
struct ClimonConn {
    // IO-owned copied log record held behind an older script's nested MONITOR records.
    // Contains value identities and text, never a command/Client ownership reference.
    struct MonitorPending {
        uint64_t id;
        uint64_t excluded;
        bool script;
        uint64_t multi_order;
        std::string line;
    };
    Client* client = nullptr;
    uint8_t reply_mode = kClimonReplyOn;
    bool monitor = false;
    bool pause_blocked = false;
    bool tracking_on = false;
    bool tracking_draining = false;  // still armed although off: see tracking_drained
    // An EXEC in flight can change this mode. Until it retires the owners keep recording
    // writes, and a whole-cache invalidation waits for the mode it leaves behind.
    bool tracking_exec = false;
    uint64_t tracking_exec_version = 0;
    uint64_t tracking_unit = UINT64_MAX;  // the EXEC child whose effect is being applied
    bool tracking_flush = false;          // owes this client a whole-cache invalidation
    // A full REDIRECT inbox coalesces many keys into this one debt. Each
    // dependent EXEC keeps a share until the flush is queued or cancelled.
    std::vector<std::shared_ptr<PubSubNotificationChain>> tracking_flush_waiters;
    bool bcast = false;
    bool optin = false;
    bool optout = false;
    bool noloop = false;
    bool caching_armed = false;  // CLIENT CACHING yes|no consumed by the next command
    bool broken_redirect = false;
    uint64_t redirect = 0;
    std::vector<std::string> prefixes;
    // The ROB dispatch number survives reparse; Op::reset does not. Only
    // armed connections carry this retry receipt, outside the locked Client.
    uint64_t gate_op_id = UINT64_MAX;
    bool gate_reply_skip = false;
    // The id behind the last command that may write, and whether one was in flight ahead of the
    // command at the gate.
    uint64_t write_end_id = 0;
    bool write_ahead = false;
    std::unordered_map<Op*, std::unique_ptr<TrackingRead>> tracking_reads;
    // All three tables move in the connection ownership commit section.
    std::unordered_map<std::string_view, TrackingPending> tracking_pending;
    std::unordered_map<std::string, TrackingEnrollment, TrackKeyHash, std::equal_to<>>
        tracking_enrolled;
    size_t enrolled_storage = 0;
    void erase_enrollment(decltype(tracking_enrolled)::iterator i) {
        enrolled_storage -= client_storage::heap(i->first);
        tracking_enrolled.erase(i);
    }
    // Invalidations in flight belong to one TRACKING configuration. This
    // side state migrates with the rest of ClimonConn at ownership commit.
    uint64_t tracking_generation = 0;
    // Only MONITOR arms this queue. Hold log records, never commands, while
    // an older script's nested records travel back to this IO owner.
    uint64_t monitor_script_id = UINT64_MAX;
    std::list<MonitorPending> monitor_pending;
    // Every command before `retired` has ended: can the first held record go now?
    bool monitor_record_due(uint64_t retired) const {
        if (monitor_script_id != UINT64_MAX) return monitor_script_id < retired;
        return !monitor_pending.empty() && (monitor_pending.front().multi_order == UINT64_MAX ||
                                            monitor_pending.front().id < retired);
    }

    // The client is blocked in a command (XREAD BLOCK). What is sent to it now can go out in front of that reply
    // (WbEngine::oob_frontier) and says nothing about the result, which can already be fixed.
    bool sends_ahead() const { return client && client->blocked(); }

    bool idle() const {
        return !pause_blocked && reply_mode == kClimonReplyOn && !monitor && !tracking_on &&
               !tracking_draining && !tracking_exec && !broken_redirect && tracking_reads.empty() &&
               monitor_script_id == UINT64_MAX && monitor_pending.empty();
    }
};

static bool climon_parse_i64(Slice value, int64_t& out);
static std::string climon_string(Slice value);
static bool climon_parse_client_type(Slice value, ClientTypeFilter& type);
static void climon_copy_client_filter(PubSubEvent& target, const PubSubEvent& source);

ClimonStartResult climon_begin_client_scatter(Client* client, const PubSubEvent& filter,
                                              ClimonPendingKind kind, bool publish = true);
ClimonStartResult climon_start_client_list(Client* client, Op& op);
ClimonStartResult climon_start_client_kill(Client* client, Op& op);
ClimonStartResult climon_start_client_unblock(Client* client, Op& op);
ClimonStartResult climon_start_client_command(Client* client, Op& op);
void climon_handle_client_request(PubSubEvent& event);
// A result that waits for commands in flight, see ClimonFenceWait.
struct ClimonFenceWait;
bool climon_under_way(const Client& client, uint64_t id, bool all) const;
bool climon_work_done(Client* client);
void climon_fence_collect(Client* client, bool all, ClimonCommands& under_way);
void climon_handle_fence_request(PubSubEvent& event);
void climon_fence_begin(Client& client, Op& op);
void climon_fence_owe(ClimonFenceWait&& wait);
uint32_t climon_fence_settle();
void climon_fence_forget(Client* client);
void climon_finish_client_pending(uint64_t conn_id);
void climon_handle_client_result(PubSubEvent& event);
bool climon_handle_event(PubSubEvent& event);

// ---- the single armed hook -----------------------------------------------------------------
// Called from parse_and_dispatch ONLY from inside the notify-armed branch.
// Returns true to HOLD the connection (CLIENT PAUSE): the frame stays unconsumed and is retried.
bool climon_armed_gate(Client* client, Op& op);
// Per-io-batch refresh of the cached armed word + pause deadline. Per batch is free.
void climon_pass_begin();
void climon_refresh_armed();
bool climon_idle_ = false;  // a record can go
bool climon_refresh_owed() const;

ClimonConn* climon_conn_find(uint64_t id);
ClimonConn& climon_conn_get(Client* client);
void climon_conn_release(uint64_t id);
void climon_track_client(Client* client);
void climon_untrack_client(Client* client);
void climon_reset_client(Client* client, Op& op);
bool climon_migration_ready(const Client* client) const;
bool client_routing_prepare(ClientMigration& migration, std::string& error);
void client_routing_commit_extract(ClientMigration& migration);
bool client_routing_install(void* opaque, Client* client, uint32_t source);
void client_routing_discard(void* opaque);
void client_routing_answered(uint64_t client_id);
bool client_find(uint64_t client_id, uint32_t& io) const;
void client_routing_cleanup_pass() {}  // routes close with their last answer
void client_routing_refresh_masks();

// ---- CLIENT REPLY ---------------------------------------------------------------------------
void climon_flush_completed(const Client& client, const Op& op);
void climon_mark_reply(Client* client, Op& op);
bool climon_reply_suppressed(Client* client);
uint32_t climon_serve_suppressed(Client* client);
uint32_t climon_prepare_suppressed(Client* client, bool& submit_allowed);

// Append an out-of-band frame to a connection this owner owns, using the same ROB-tail rule
// pub/sub delivery uses so a push can never overtake a command already parsed ahead of it.
void climon_push_wire(Client* client, const std::string& frame);

// ---- CLIENT UNBLOCK -------------------------------------------------------------------------
bool climon_unblock_local(uint64_t id, bool error_flavor);

// ---- CLIENT PAUSE ---------------------------------------------------------------------------
bool climon_pause_holds(const Client& client, Op& op);
bool climon_pause_armed() const { return (climon_armed_cached_ & Server::kClimonPause) != 0; }
void climon_release_pause();

// ---- MONITOR --------------------------------------------------------------------------------
void climon_monitor_feed(Client* client, Op& op);
void climon_unpark_paused(Client* client);
void climon_monitor_broadcast(std::string line, uint64_t excluded = 0);
void climon_monitor_flush(ClimonConn& state, uint64_t completed, bool before_script = false);
void climon_monitor_script_deliver(uint64_t writer_id, std::vector<MonitorScriptLine>& lines);
void climon_monitor_format(Client* client, Op& op, std::string& out);
void climon_monitor_deliver(const std::string& line, uint64_t excluded = 0);
ClimonStartResult climon_start_monitor(Client* client, Op& op);
void climon_monitor_stop(Client* client, uint64_t id);

// ---- CLIENT TRACKING (tracking.cc) ----------------------------------------------------------
friend void tracking_observe_read(Shard&, Op&);
friend void tracking_execute_read(Shard&, Op&);
friend void tracking_observe_local(Server&, Op&, uint64_t);
friend void tracking_observe_wake(Shard&, Op&);
friend void tracking_note_script_read(Op&, Slice, uint64_t);
void tracking_reply_trackinginfo(Client* client, Op& op);
ClimonStartResult tracking_client_subcommand(Client* client, Op& op);
void tracking_register_read(Client* client, ClimonConn& state, Op& op);
void tracking_retire_read(Client& client, Op& op);
ClimonStartResult tracking_ack_enable(Client* client, Op& op);
// May a client be told that its reads are tracked, and would another pass of this IO bring that nearer?
bool tracking_ready(uint64_t version);
bool tracking_ready_soon(uint64_t version) const;
// This worker's part of that: is no write left that was under way when the fence was raised?
bool tracking_none_left();
bool tracking_none_left_soon() const;
void tracking_wake_workers();
friend void notify_tracking_multi_writes(IoLoop&, NotifyBatch*, uint64_t, uint64_t);
// The part of a CLIENT TRACKING mode that later commands are checked against, and one change.
struct TrackingMode {
    bool on = false, bcast = false, optin = false, optout = false;
    std::vector<std::string> prefixes;
};
struct TrackingChange {
    bool enable = false, bcast = false, optin = false, optout = false, noloop = false;
    uint64_t redirect = 0;
    std::vector<std::string> prefixes;
};
static TrackingMode tracking_mode(const ClimonConn* state);
static bool tracking_parse_change(const TrackingMode& held, Op& op, TrackingChange& change);
static void tracking_simulate(const Op& child, TrackingMode& mode, bool& caching);
bool tracking_exec_begin(Client& client);
void tracking_exec_end(Client& client);
ClimonStartResult tracking_exec_child(Client& client, Op& child, uint64_t unit);
void tracking_prepare_multi(Client& client, MultiExecState& state);
void tracking_finish_multi(Client& client, MultiExecState& state, NotifyBatch* batch,
                           bool retired = true);
void tracking_retire_exec_read(Client& client, Op& op, NotifyBatch* batch, uint64_t order,
                               bool committed);
bool tracking_retire_plain(Client* client);
using TrackedKeys =
    std::unordered_map<std::string, std::vector<uint64_t>, TrackKeyHash, std::equal_to<>>;
void tracking_register_key(uint64_t id, const std::string& key, TrackingEnrollment entry);
void tracking_settle_read(ClimonConn& state, uint64_t id, Op& op, const TrackingRead& receipt,
                          size_t i);
void tracking_release_read(ClimonConn& state, TrackingRead& receipt);
void tracking_give_up(ClimonConn& state, Op& op);
void tracking_wait_end(ClimonConn& state, TrackingPending& pending);
void tracking_drained(ClimonConn& state);
void tracking_forget_client(uint64_t id, ClimonConn& state);
// This IO's side of the shared key index (TrackRoutes in tracking.cc).
bool tracking_holds(std::string_view key) const;
TrackingPending* tracking_wait(ClimonConn& state, uint64_t id, std::string_view key,
                               uint64_t receipt);
bool tracking_unenroll(TrackedKeys::iterator key, size_t owner);
void tracking_withdraw_all();
void tracking_note_bcast(uint64_t id, bool added);
Client* tracking_target(uint64_t id) const;
void tracking_invalidate_local(Slice key, uint64_t writer_id, uint64_t stamp,
                               const std::shared_ptr<PubSubNotificationChain>& chain = {});
void tracking_handle_event(PubSubEvent& event);
void tracking_broadcast_keys(const std::vector<std::string>& keys, uint64_t writer_id,
                             uint64_t stamp);
void tracking_post_keys(const std::vector<PubSubEventItem>& items, uint64_t writer_id,
                        const std::shared_ptr<PubSubNotificationChain>& chain = {});
template <typename Wanted>
void tracking_post_items(uint32_t io, const std::vector<PubSubEventItem>& items, Wanted&& wanted,
                         uint64_t writer_id, const std::shared_ptr<PubSubNotificationChain>& chain);
void tracking_broadcast_flush();
void tracking_request_flush(const ClimonIoMask& targets);
void tracking_request_flush();
void tracking_owe_flush(ClimonIoMask targets);
uint32_t tracking_flush_pass();
void tracking_defer_flush(ClimonConn& state, const std::shared_ptr<PubSubNotificationChain>& chain);
void tracking_release_flush(ClimonConn& state);
uint32_t tracking_bcast_flush(const std::shared_ptr<PubSubNotificationChain>& chain = {});
void tracking_deliver_frame(ClimonConn& state, uint64_t owner_id, Slice key, bool flush,
                            bool batched = false,
                            const std::shared_ptr<PubSubNotificationChain>& chain = {});
void tracking_redirect_broken(ClimonConn& state);
void tracking_emit_invalidation(Client* target, bool redirected, Slice key, bool flush,
                                bool batched);
void tracking_note_prefix_registered(const std::string& prefix, bool added);
void tracking_route_hold(const std::vector<std::string>& keys);
void tracking_route_release(const std::vector<std::string>& keys, size_t count);
void tracking_depart(uint64_t id, const ClimonConn& state);
void tracking_arrive(uint64_t id, ClimonConn& state);
ClimonIoMask tracking_moved_to() const;
void tracking_forward_stale(const PubSubEvent& event);

// The sender owns the in-flight count through payload construction and
// queue growth. Only a successful post transfers it to the receiver.
struct ClimonEvent {
    IoLoop& owner;
    PubSubEvent* event;
    ClimonEvent(IoLoop& loop, PubSubEventKind kind)
        : owner(loop), event(loop.pubsub_new_event(kind)) {}
    ~ClimonEvent() {
        if (event) owner.pubsub_delete_event(event);
    }
    ClimonEvent(const ClimonEvent&) = delete;
    ClimonEvent& operator=(const ClimonEvent&) = delete;
    PubSubEvent& operator*() { return *event; }
    PubSubEvent* operator->() { return event; }
    void post(uint32_t io) {
        owner.pubsub_post(io, event);
        event = nullptr;
    }
    // False when the destination has no room for `bytes` more.
    bool post_within(uint32_t io, uint64_t bytes) {
        if (!owner.pubsub_post_within(io, event, bytes)) return false;
        event = nullptr;
        return true;
    }
};

// ---- lane state (true cold tail of IoLoop) --------------------------------------------------
std::unordered_map<uint64_t, ClimonPending> climon_pending_;
// A result this owner still owes to another connection's command, because connections here had
// commands under way when the request came: to CLIENT KILL for the victims it closed, to CLIENT
// PAUSE and to an ACL change for every connection. The result is posted when the last listed
// command has taken its effect, so the caller can use the reply as a point after which nothing
// of them changes any more, as in Redis. Nothing is kept per command of anybody: the list is
// made when a request arrives and looked through at pass boundaries while it exists. A listed
// connection stays allocated; its release and its move to another IO take it off the list
// first, and both need its commands to be finished.
struct ClimonFenceWait {
    uint32_t origin_io = 0;
    uint64_t conn_id = 0;
    uint64_t op_id = 0;
    uint64_t count = 0;  // victims of a CLIENT KILL
    PubSubEventKind result = PubSubEventKind::ClientKillResult;
    ClimonCommands under_way;
};
std::vector<ClimonFenceWait> climon_fence_waits_;
std::unordered_map<uint64_t, ClimonConn> climon_conn_;
// key -> ids of THIS owner's tracking clients. Single-owner: only this io thread reads or
// writes it, so no lock sits on any armed path.
TrackedKeys climon_track_keys_;
WaitingKeys tracking_waiting_;
uint64_t tracking_receipts_ = 0;  // names each receipt, see TrackingPending::receipt
std::unordered_map<std::string, uint32_t, TrackKeyHash, std::equal_to<>>
    tracking_departed_;                         // key -> open routes that need it
std::unordered_set<uint64_t> routing_arrived_;  // connections here whose old route is still open
// The BCAST prefixes of this IO's clients. A changed key looks itself up once per length that any
// prefix here has, so its cost follows neither the clients nor the prefixes. All members of a
// prefix share one batch of changed keys. order counts the changes; a member is owed those after
// it joined. An entry leaves with its last member, after its batch.
struct TrackingPrefix {
    struct Member {
        ClimonConn* state;  // BCAST clients do not move
        uint64_t since;
    };
    struct Change {
        uint64_t stamp;
        uint64_t writer;
        uint64_t order;
    };
    std::map<uint64_t, Member> members;  // by client id
    std::unordered_map<std::string, Change, TrackKeyHash, std::equal_to<>> changed;
    bool dirty = false;  // listed in tracking_dirty_
};
using TrackingPrefixes =
    std::unordered_map<std::string, TrackingPrefix, TrackKeyHash, std::equal_to<>>;
void tracking_bcast_drop(TrackingPrefixes::value_type& entry);
void tracking_bcast_frames(TrackingPrefixes::value_type& entry, uint32_t& work,
                           const std::shared_ptr<PubSubNotificationChain>& chain);
TrackingPrefixes tracking_prefixes_;
std::map<size_t, size_t> tracking_prefix_lengths_;           // length -> prefixes of that length
std::vector<TrackingPrefixes::value_type*> tracking_dirty_;  // with a batch to send
uint64_t tracking_changes_ = 0;
// Whole-cache invalidations still to hand on: owed to all clients of this IO, and to single ones
// (ClimonConn::tracking_flush).
bool tracking_flush_owed_ = false;
bool tracking_flush_clients_ = false;
bool tracking_own_flush_ = false;  // applying the FLUSH of a connection that retires it now
// The newest config version a held EXEC waits for (tracking_exec_begin).
mutable uint64_t tracking_exec_until_ = 0;
uint32_t climon_armed_cached_ = 0;
bool climon_armed_dirty_ = false;  // a cold command changed the armed word mid-pass
uint8_t climon_pause_mode_ = 0;    // as of the last climon_refresh_armed
uint64_t climon_pause_deadline_ms_ = 0;
uint32_t climon_local_monitors_ = 0;
uint32_t climon_local_trackers_ = 0;
uint32_t climon_local_reply_ = 0;
uint64_t climon_monitor_clock_ms_ = 0;

// Keyspace events of one root are bounded by the pubsub hard limit and never dropped for the
// load of others. The queue of chains is bounded instead: at a full limit this IO parses no
// further write (climon_armed_gate), and half of it drained lets the held connections go on.
bool notify_held_ = false;
// Its memory comes out of what the system can give for replies that nobody has read (output_limit::credit),
// so a shortage sees it. What that does not cover makes the backlog full, as the limit does.
uint64_t notify_uncovered_ = 0;
bool notify_backlog_full() const {
    const uint64_t limit = srv_->pubsub_hard_limit();
    return notify_uncovered_ ||
           (limit && srv_->notify_backlog(self_->id()).load(std::memory_order_relaxed) >= limit);
}
bool notify_window_full(Client& client);
void notify_backlog_add(uint64_t bytes) {
    auto& backlog = srv_->notify_backlog(self_->id());
    backlog.store(backlog.load(std::memory_order_relaxed) + bytes, std::memory_order_relaxed);
    if (!output_limit::credit.take(bytes, false)) notify_uncovered_ += bytes;
}
void notify_backlog_release(uint64_t bytes);
void notify_going_add(uint64_t bytes) {  // to take away, add the negative
    auto& going = srv_->notify_going(self_->id());
    going.store(going.load(std::memory_order_relaxed) + bytes, std::memory_order_relaxed);
}
// No line of MONITOR is dropped either: this IO parses a further command only while no monitor's
// inbox makes its line wait (PubSubInbox::line_waits).
bool monitor_held_ = false;
ClimonIoMask monitor_waited_;  // where it has waited since its last line
bool climon_monitor_full();
void climon_release_held();

// Delivery shares the owner-local pass with MONITOR and tracking. Reserve one
// retry position per possible destination, even before the first payload.
ClimonIoMask delivery_markers_;
void delivery_marker(ThreadCtx& peer, bool owed) {
    if (owed && peer.post<Door::Client>(*self_, ring_, nullptr) == Posted::Kept) {
        delivery_markers_.add(peer.id());
        pubsub_pass_pending_ = true;
    }
}
uint32_t delivery_retry_markers();
