// notify.h -- keyspace-notification integration at the executor/IO retirement seam.
//
// The implementation lives in notify.inc and is textually included by xshard.cc. The command
// registry carries clean and armed handler pointers; IO selects once per operation, so disabled
// handlers contain no notification tests or context gates. Channel construction, batching, and
// publication remain out of line.
#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "../base/slice.h"
#include "../core/climon_mask.h"
#include "../core/pubsub_event.h"

namespace tomo {

class Client;
class IoLoop;
class Op;
class FlatStore;
class Server;
class Shard;
class ThreadCtx;
class Ring;
class LoopSignals;
struct KvObj;
struct ScatterState;
struct NotifyPlace;
struct PubSubNotificationChain;

inline constexpr std::string_view kEventHeads[] = {"__keyspace@", "__keyevent@"};  // by route

// Every key in a database can produce every event kind. Hash their common part so the two
// publications of a change can go through one home, even when a subscriber listens to both.
// Subscription, explicit PUBLISH, NUMSUB and moves must all use the same choice.
inline Slice notify_home_key(Slice channel) {
    const auto name = channel.sv();
    static_assert(kEventHeads[0].size() == kEventHeads[1].size());
    if (name.starts_with(kEventHeads[0]) || name.starts_with(kEventHeads[1])) {
        const auto db = name.substr(kEventHeads[0].size());
        size_t n = 0;
        while (n < db.size() && db[n] >= '0' && db[n] <= '9') ++n;
        if (n && db.substr(n).starts_with("__:")) return Slice(db.data(), n);
    }
    return channel;
}

inline constexpr uint32_t NOTIFY_KEYSPACE = 1u << 0;
inline constexpr uint32_t NOTIFY_KEYEVENT = 1u << 1;
inline constexpr uint32_t NOTIFY_GENERIC = 1u << 2;
inline constexpr uint32_t NOTIFY_STRING = 1u << 3;
inline constexpr uint32_t NOTIFY_LIST = 1u << 4;
inline constexpr uint32_t NOTIFY_SET = 1u << 5;
inline constexpr uint32_t NOTIFY_HASH = 1u << 6;
inline constexpr uint32_t NOTIFY_ZSET = 1u << 7;
inline constexpr uint32_t NOTIFY_EXPIRED = 1u << 8;
inline constexpr uint32_t NOTIFY_EVICTED = 1u << 9;
inline constexpr uint32_t NOTIFY_STREAM = 1u << 10;
inline constexpr uint32_t NOTIFY_KEY_MISS = 1u << 11;
// 1<<12 is NOTIFY_LOADED in Redis and deliberately has no flag character.
inline constexpr uint32_t NOTIFY_MODULE = 1u << 13;
inline constexpr uint32_t NOTIFY_NEW = 1u << 14;
inline constexpr uint32_t NOTIFY_ALL = 0x000027fcu;
// Lane F synthetic class. It is NEVER produced by parse_notify_flags and never serialized, so
// CONFIG GET notify-keyspace-events keeps reporting exactly what the operator configured. Its
// only job is to let CLIENT TRACKING arm the same executor-side key observer without adding a
// second armed load to notify_record.
inline constexpr uint32_t NOTIFY_TRACKING = 1u << 20;
// IO-owned receipt: strict EXEC already broadcast this child's invalidations.
// Retain TRACKING itself for retirement's local read-enrollment replay.
inline constexpr uint32_t NOTIFY_TRACKING_SENT = 1u << 22;
// Periodic SAVE reuses the exact successful-mutation fire points of the armed handlers. It never
// becomes a pub/sub route and never allocates a NotifyBatch; it only increments the owner-local
// shard counter before the ordinary route gate below.
inline constexpr uint32_t NOTIFY_SAVE = 1u << 21;
inline constexpr uint32_t NOTIFY_ROUTES = NOTIFY_KEYSPACE | NOTIFY_KEYEVENT | NOTIFY_TRACKING;
inline constexpr uint32_t NOTIFY_OBSERVERS = NOTIFY_TRACKING | NOTIFY_SAVE;

// Synthetic observers need every ordinary mutation class, but those classes must not become
// operator-visible pub/sub classes. Derive the routes for this event separately: K/E require the
// configured class itself, while tracking observes the same A-class mutation surface as before.
inline uint32_t notify_routes_for_class(uint32_t mask, uint32_t cls) {
    uint32_t routes = (mask & cls) ? mask & (NOTIFY_KEYSPACE | NOTIFY_KEYEVENT) : 0u;
    if ((mask & NOTIFY_TRACKING) && (NOTIFY_ALL & cls)) routes |= NOTIFY_TRACKING;
    return routes;
}

inline bool parse_notify_flags(Slice input, uint32_t& flags) {
    uint32_t parsed = 0;
    for (uint32_t i = 0; i < input.n; i++) {
        switch (input.p[i]) {
            case 'K':
                parsed |= NOTIFY_KEYSPACE;
                break;
            case 'E':
                parsed |= NOTIFY_KEYEVENT;
                break;
            case 'g':
                parsed |= NOTIFY_GENERIC;
                break;
            case '$':
                parsed |= NOTIFY_STRING;
                break;
            case 'l':
                parsed |= NOTIFY_LIST;
                break;
            case 's':
                parsed |= NOTIFY_SET;
                break;
            case 'h':
                parsed |= NOTIFY_HASH;
                break;
            case 'z':
                parsed |= NOTIFY_ZSET;
                break;
            case 'x':
                parsed |= NOTIFY_EXPIRED;
                break;
            case 'e':
                parsed |= NOTIFY_EVICTED;
                break;
            case 't':
                parsed |= NOTIFY_STREAM;
                break;
            case 'm':
                parsed |= NOTIFY_KEY_MISS;
                break;
            case 'd':
                parsed |= NOTIFY_MODULE;
                break;
            case 'n':
                parsed |= NOTIFY_NEW;
                break;
            case 'A':
                parsed |= NOTIFY_ALL;
                break;
            default:
                return false;
        }
    }
    flags = parsed;
    return true;
}

inline std::string serialize_notify_flags(uint32_t flags) {
    std::string out;
    if ((flags & NOTIFY_ALL) == NOTIFY_ALL) {
        out.push_back('A');
    } else {
        static constexpr struct {
            uint32_t bit;
            char flag;
        } classes[] = {
            {NOTIFY_GENERIC, 'g'}, {NOTIFY_STRING, '$'},  {NOTIFY_LIST, 'l'},
            {NOTIFY_SET, 's'},     {NOTIFY_HASH, 'h'},    {NOTIFY_ZSET, 'z'},
            {NOTIFY_EXPIRED, 'x'}, {NOTIFY_EVICTED, 'e'}, {NOTIFY_STREAM, 't'},
            {NOTIFY_MODULE, 'd'},  {NOTIFY_NEW, 'n'},
        };
        for (const auto& entry : classes)
            if (flags & entry.bit) out.push_back(entry.flag);
    }
    if (flags & NOTIFY_KEYSPACE) out.push_back('K');
    if (flags & NOTIFY_KEYEVENT) out.push_back('E');
    if (flags & NOTIFY_KEY_MISS) out.push_back('m');
    return out;
}

enum class NotifyEventId : uint8_t {
    Set,
    Expire,
    Del,
    Persist,
    RenameFrom,
    RenameTo,
    MoveFrom,
    MoveTo,
    CopyTo,
    Restore,
    Setrange,
    Append,
    Incrby,
    Incrbyfloat,
    Setbit,
    Pfadd,
    Lpush,
    Rpush,
    Lpop,
    Rpop,
    Linsert,
    Lset,
    Lrem,
    Ltrim,
    Sortstore,
    Sadd,
    Srem,
    Spop,
    Sinterstore,
    Sunionstore,
    Sdiffstore,
    Hset,
    Hincrby,
    Hincrbyfloat,
    Hdel,
    Hexpire,
    Hpersist,
    Hexpired,
    Zadd,
    Zincr,
    Zrem,
    Zremrangebyrank,
    Zremrangebyscore,
    Zremrangebylex,
    Zpopmin,
    Zpopmax,
    Zrangestore,
    Zunionstore,
    Zinterstore,
    Zdiffstore,
    Geosearchstore,
    Georadiusstore,
    Xadd,
    Xdel,
    Xtrim,
    XgroupCreate,
    XgroupDestroy,
    XgroupCreateconsumer,
    XgroupDelconsumer,
    XgroupSetid,
    Xsetid,
    Expired,
    Evicted,
    Keymiss,
    New,
};

// Independent of pub/sub configuration; only armed handlers call this observer.
void watch_record_modified(Shard&, Slice);
bool watch_notification_mutates(NotifyEventId);
void log_record_effect();  // watch_modified.h
bool log_effect_wanted();
// A change that WATCH does not see: what belongs to a stream and is none of its entries.
constexpr bool notify_group_change(NotifyEventId event) {
    return event == NotifyEventId::XgroupCreate || event == NotifyEventId::XgroupDestroy ||
           event == NotifyEventId::XgroupCreateconsumer ||
           event == NotifyEventId::XgroupDelconsumer || event == NotifyEventId::XgroupSetid ||
           event == NotifyEventId::Xsetid;
}
void watch_record_notification(Shard&, NotifyEventId, Slice);

struct FlatNotifySink {
    void* context = nullptr;
    bool (*enabled)(void*, uint32_t) = nullptr;
    void (*emit)(void*, uint32_t, NotifyEventId, Slice) = nullptr;
};

struct NotifyRecord;
struct NotifyBatch;
std::string climon_monitor_script_format(Op& op);
struct MonitorScriptLine {
    uint64_t multi_order;
    std::string line;
};
void notify_monitor_script(Shard& shard, Op& parent, Op& nested, uint64_t multi_order);

struct NotifyOut {
    uint32_t routes = 0;
    NotifyEventId event = NotifyEventId::Expired;
    uint8_t db = 0;
    std::string key;
    uint64_t tracking_stamp = 0;
    NotifyTurn turn;  // none for an invalidation without an event
};

struct NotifyShardState {
    // Armed script context survives the nested handler's notify wrapper.
    Op* call_source = nullptr;
    uint64_t call = 0;
    uint64_t extended_unit = 0;
    // Where the last key of the current source matched. A new context starts over.
    const Op* arg_source = nullptr;
    uint32_t arg_hint = 1;
    std::deque<NotifyOut> keyless;
    // The last event of `keyless`: what the owner does by itself keeps its order, as the commands of
    // one connection do.
    std::shared_ptr<NotifyPlace> last;
};

// Does anybody listen to keyspace events at all?
bool notify_any_interest();

// An MSET keeps nobody from its keys. Whether it comes before or after a command that changes one of them
// is a matter of their tickets, and the events have to follow (docs/design/keyspace-events.md). So each takes its
// places in one step with its ticket: the MSET under the locks of all its lines, the command under this
// one. As long as it is held no MSET that somebody hears and that has a key in this shard gets its ticket.
// The command waits under it for the decisions that are under way (Server::Deciding): none of them may
// record an event.
class NotifyHold {
public:
    NotifyHold(Shard& shard, Op& carrier);
    void place(uint64_t hash);

private:
    std::unique_lock<std::mutex> recording_, line_;
    Server& server_;
    std::shared_ptr<NotifyPlace> unit_;
};
// For the finalizer of a scattered write. If it is an MSET that somebody hears: takes its places, and
// keeps the lines closed until the locks are dropped.
std::vector<std::unique_lock<std::mutex>> notify_place_mset(Server& server, ScatterState& state);
// For a script over several shards that has installed all its changes: takes its places. Until it is
// decided nobody else changes those keys without refusing it, and no lapsed value of them is taken away.
void notify_place_script(Server& server, ScatterState& state);

// EX side.  The current carrier/source context is installed only while notifications are live.
void notify_execute_enter(Shard& shard, Op& carrier, Op& source, uint64_t order_base = 0);
void notify_execute_source(Shard& shard, Op& source, uint64_t order_base = 0);
void notify_execute_leave(Shard& shard);
void notify_execute_handler(Shard& shard, Op& op, void (*handler)(Shard&, Op&));
bool notify_record_slow(Shard& shard, Op& source, uint32_t mask, uint32_t cls, NotifyEventId event,
                        Slice key);
bool notify_record_keyless_slow(Shard& shard, uint32_t mask, uint32_t cls, NotifyEventId event,
                                Slice key);

// Dependent templates let this narrow header keep Shard forward-declared while still inlining the
// sole feature-off gate at every candidate fire point. Subscriber/batch machinery is out of line.
template <typename ShardLike>
inline bool notify_record(ShardLike& shard, Op& source, uint32_t cls, NotifyEventId event,
                          Slice key, bool report_watch = true) {
    if constexpr (requires { shard.has_watches(); }) {
        if (report_watch && watch_notification_mutates(event))
            watch_record_notification(shard, event, key);
        else if (notify_group_change(event))
            log_record_effect();
    }
    const uint32_t mask = shard.notify_mask();
    const bool observed = (mask & NOTIFY_OBSERVERS) && (NOTIFY_ALL & cls);
    if (__builtin_expect((mask & cls) == 0 && !observed, true)) return false;
    const bool save_observed = observed && (mask & NOTIFY_SAVE);
    if (save_observed) shard.note_save_change();
    const uint32_t routes = notify_routes_for_class(mask, cls);
    if (!routes) return save_observed;
    return notify_record_slow(shard, source, routes, cls, event, key);
}

template <typename ShardLike>
inline bool notify_record_keyless(ShardLike& shard, uint32_t cls, NotifyEventId event, Slice key) {
    if constexpr (requires { shard.has_watches(); })
        if (watch_notification_mutates(event)) watch_record_notification(shard, event, key);
    const uint32_t mask = shard.notify_mask();
    const bool observed = (mask & NOTIFY_OBSERVERS) && (NOTIFY_ALL & cls);
    if (__builtin_expect((mask & cls) == 0 && !observed, true)) return false;
    const bool save_observed = observed && (mask & NOTIFY_SAVE);
    if (save_observed) shard.note_save_change();
    const uint32_t routes = notify_routes_for_class(mask, cls);
    if (!routes) return save_observed;
    return notify_record_keyless_slow(shard, routes, cls, event, key);
}
// A channel or pattern got its first subscriber at one of its homes, or lost the last one there.
// Names no event can reach are ignored.
void notify_subscription(const std::string& name, bool pattern, bool added);
// A NotPossible overwrite probe can reap before insert_notify sees the old key.
void notify_overwrite_expiry(Shard& shard, uint64_t expired_before, Slice key);
// Empty image application distinguishes explicit STORE deletion from expiry.
void notify_erase_image(Shard& shard, uint64_t hash, Slice key, bool suppress_del);
bool notify_flat_enabled(void* shard, uint32_t cls);
void notify_flat_emit(void* shard, uint32_t cls, NotifyEventId event, Slice key);
void notify_bind_flat_store(FlatStore* store, FlatNotifySink* sink);
void notify_flat_store_emit(const FlatStore* store, uint32_t cls, NotifyEventId event, Slice key);
// A lookup is about to delete this elapsed key. Every such delete passes here, whichever lookup
// it is, so each reports exactly one Expired.
void notify_flat_store_reap(uint16_t binding, Slice key);
// While version records live, a lookup leaves an elapsed value in place. The version installed
// over it is then its expiry, if that version's unit commits. `state`: what the key held before it
// (FlatStore::atomic_state_before), which is not always what the write has found in the table.
void notify_state_over(Shard& shard, Op* source, uint64_t hash, Slice key, const KvObj* state);
// The same for a write that has no record yet and has displaced `in_table`.
void notify_displaced(Shard& shard, Op* source, uint64_t hash, Slice key, KvObj* in_table);
// The same for an MSET that no claims protect, with the record that it is preparing. It has not looked at the
// key and asks for its state only if the lifetime of `in_table` is over.
void notify_mset_displaced(Shard& shard, void* prepared, uint64_t hash, Slice key, KvObj* in_table);

// The registry points at this wrapper only in its armed shadow row. Context setup, mask reads, and
// recording therefore have no representation in the clean handler specialization or ExLoop.
template <auto Handler>
void notify_handler(Shard& shard, Op& op) {
    notify_execute_handler(shard, op, Handler);
}

// Lane B: one bounded executor pass, using a non-blocking marker post to the nearest/home IO.
uint32_t notify_ex_pass_entry(Server& server, Shard& shard, uint32_t producer, ThreadCtx& thread,
                              Ring& ring, LoopSignals& signals, uint32_t limit = UINT32_MAX);
// Fix the byte limit of this EXEC before a child can change it.
void notify_open_root(Shard& shard);

// Tracking-only certificates. No locked structure carries this state.
uint64_t tracking_clock_observe();
uint64_t tracking_clock_commit();
// The IOs that hold this key, or a BCAST prefix. Call it after the change is visible.
ClimonIoMask tracking_route(Slice key);
void tracking_observe_read(Shard& shard, Op& op);
void tracking_execute_read(Shard& shard, Op& op);
void tracking_observe_local(Server& server, Op& op, uint64_t stamp);
// A parked XREAD's owner found it ready and captured its reply: that capture's certificate.
void tracking_observe_wake(Shard& shard, Op& op);
// A script's read-only command read this declared key; it enrolls at the script's retirement.
void tracking_note_script_read(Op& parent, Slice key, uint64_t call);
void notify_tracking_commit(Op& op);

// IO retirement.  Special states surrender their batch before their existing destructor runs.
NotifyBatch* notify_take_batch(Op& op);
// Nobody is told of a change that the next read cannot find yet. The default order acknowledges a write
// before the watermark has passed its ticket. Who dropped a copy in that moment would read the old value
// again, and no second word comes. It waits for a few instructions of other commits (atomic_commit_reach).
// Strict order replies behind the watermark.
void notify_shown_first(Server& server, const Client& client, const Op& op);
// The events of a command that is over, once its changes are shown.
NotifyBatch* notify_take_shown(Server& server, const Client& client, Op& op);
void notify_tracking_multi_writes(IoLoop& loop, NotifyBatch* batch, uint64_t writer,
                                  uint64_t order);
std::shared_ptr<PubSubNotificationChain> notify_tracking_multi_chain(NotifyBatch* batch,
                                                                     uint64_t writer,
                                                                     uint64_t order);
std::shared_ptr<PubSubNotificationChain> notify_tracking_multi_stage(
    std::atomic<NotifyBatch*>& slot, uint64_t writer, uint64_t order);
struct MultiExecState;
using MultiTrackingVisitor = void (*)(void*, Op&, bool, bool, bool, bool&, uint64_t);
void multi_tracking_visit(MultiExecState&, void*, MultiTrackingVisitor);
uint64_t notify_tracking_read_stamp(NotifyBatch* batch, Slice key, uint64_t unit,
                                    uint64_t call = 0);
uint64_t notify_tracking_plain_stamp(Op& op, Slice key, uint64_t call);
std::shared_ptr<PubSubNotificationChain> notify_multi_before(Client& client, Server& server,
                                                             NotifyBatch* batch, uint64_t order);
// A message or a stage that a command of this connection sends comes behind the connection's events.
void notify_behind_connection(Client& client, PubSubNotificationChain& chain);
// `client`: the connection that got to these events, if they come from one.
void notify_retire_batch_entry(IoLoop& loop, NotifyBatch* batch, uint64_t writer_id = 0,
                               Client* client = nullptr);
void notify_discard_batch(NotifyBatch* batch);
void notify_discard_speculative(std::atomic<NotifyBatch*>& slot, uint64_t writer_id);
void notify_abort_op(Op& op);
void notify_xshard_finished(Shard& shard, Op& op, ScatterState& state);

}  // namespace tomo
