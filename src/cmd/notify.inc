// notify.inc -- out-of-line keyspace-notification recording and publication.
// Textually included by xshard.cc after the scatter, blocking, and MULTI state definitions.

#include "notify_batch.h"
#include "prefix_table.h"

namespace tomo {

namespace {

// Built before worker threads start, then immutable. The indirection is reached only after a
// lookup, cron or eviction has selected a real victim. A store keeps its position from 1, not the
// pointer: that fits its padding and preserves both its size and every enclosing Shard offset.
std::vector<FlatNotifySink*> g_notify_flat_sinks;

const char* notify_event_name(NotifyEventId event) {
    switch (event) {
        case NotifyEventId::Set:
            return "set";
        case NotifyEventId::Expire:
            return "expire";
        case NotifyEventId::Del:
            return "del";
        case NotifyEventId::Persist:
            return "persist";
        case NotifyEventId::RenameFrom:
            return "rename_from";
        case NotifyEventId::RenameTo:
            return "rename_to";
        case NotifyEventId::MoveFrom:
            return "move_from";
        case NotifyEventId::MoveTo:
            return "move_to";
        case NotifyEventId::CopyTo:
            return "copy_to";
        case NotifyEventId::Restore:
            return "restore";
        case NotifyEventId::Setrange:
            return "setrange";
        case NotifyEventId::Append:
            return "append";
        case NotifyEventId::Incrby:
            return "incrby";
        case NotifyEventId::Incrbyfloat:
            return "incrbyfloat";
        case NotifyEventId::Setbit:
            return "setbit";
        case NotifyEventId::Pfadd:
            return "pfadd";
        case NotifyEventId::Lpush:
            return "lpush";
        case NotifyEventId::Rpush:
            return "rpush";
        case NotifyEventId::Lpop:
            return "lpop";
        case NotifyEventId::Rpop:
            return "rpop";
        case NotifyEventId::Linsert:
            return "linsert";
        case NotifyEventId::Lset:
            return "lset";
        case NotifyEventId::Lrem:
            return "lrem";
        case NotifyEventId::Ltrim:
            return "ltrim";
        case NotifyEventId::Sortstore:
            return "sortstore";
        case NotifyEventId::Sadd:
            return "sadd";
        case NotifyEventId::Srem:
            return "srem";
        case NotifyEventId::Spop:
            return "spop";
        case NotifyEventId::Sinterstore:
            return "sinterstore";
        case NotifyEventId::Sunionstore:
            return "sunionstore";
        case NotifyEventId::Sdiffstore:
            return "sdiffstore";
        case NotifyEventId::Hset:
            return "hset";
        case NotifyEventId::Hincrby:
            return "hincrby";
        case NotifyEventId::Hincrbyfloat:
            return "hincrbyfloat";
        case NotifyEventId::Hdel:
            return "hdel";
        case NotifyEventId::Hexpire:
            return "hexpire";
        case NotifyEventId::Hpersist:
            return "hpersist";
        case NotifyEventId::Hexpired:
            return "hexpired";
        case NotifyEventId::Zadd:
            return "zadd";
        case NotifyEventId::Zincr:
            return "zincr";
        case NotifyEventId::Zrem:
            return "zrem";
        case NotifyEventId::Zremrangebyrank:
            return "zremrangebyrank";
        case NotifyEventId::Zremrangebyscore:
            return "zremrangebyscore";
        case NotifyEventId::Zremrangebylex:
            return "zremrangebylex";
        case NotifyEventId::Zpopmin:
            return "zpopmin";
        case NotifyEventId::Zpopmax:
            return "zpopmax";
        case NotifyEventId::Zrangestore:
            return "zrangestore";
        case NotifyEventId::Zunionstore:
            return "zunionstore";
        case NotifyEventId::Zinterstore:
            return "zinterstore";
        case NotifyEventId::Zdiffstore:
            return "zdiffstore";
        case NotifyEventId::Geosearchstore:
            return "geosearchstore";
        case NotifyEventId::Georadiusstore:
            return "georadiusstore";
        case NotifyEventId::Xadd:
            return "xadd";
        case NotifyEventId::Xdel:
            return "xdel";
        case NotifyEventId::Xtrim:
            return "xtrim";
        case NotifyEventId::XgroupCreate:
            return "xgroup-create";
        case NotifyEventId::XgroupDestroy:
            return "xgroup-destroy";
        case NotifyEventId::XgroupCreateconsumer:
            return "xgroup-createconsumer";
        case NotifyEventId::XgroupDelconsumer:
            return "xgroup-delconsumer";
        case NotifyEventId::XgroupSetid:
            return "xgroup-setid";
        case NotifyEventId::Xsetid:
            return "xsetid";
        case NotifyEventId::Expired:
            return "expired";
        case NotifyEventId::Evicted:
            return "evicted";
        case NotifyEventId::Keymiss:
            return "keymiss";
        case NotifyEventId::New:
            return "new";
    }
    return "";
}

uint32_t notify_event_priority(NotifyEventId event) {
    switch (event) {
        case NotifyEventId::Expired:
            return 0;
        case NotifyEventId::New:
            return 1;
        case NotifyEventId::Set:
        case NotifyEventId::Setrange:
        case NotifyEventId::Append:
        case NotifyEventId::Incrby:
        case NotifyEventId::Incrbyfloat:
        case NotifyEventId::Setbit:
        case NotifyEventId::Pfadd:
        case NotifyEventId::Lpush:
        case NotifyEventId::Rpush:
        case NotifyEventId::Lpop:
        case NotifyEventId::Rpop:
        case NotifyEventId::Linsert:
        case NotifyEventId::Lset:
        case NotifyEventId::Lrem:
        case NotifyEventId::Ltrim:
        case NotifyEventId::Sortstore:
        case NotifyEventId::Sadd:
        case NotifyEventId::Srem:
        case NotifyEventId::Spop:
        case NotifyEventId::Sinterstore:
        case NotifyEventId::Sunionstore:
        case NotifyEventId::Sdiffstore:
        case NotifyEventId::Hset:
        case NotifyEventId::Hincrby:
        case NotifyEventId::Hincrbyfloat:
        case NotifyEventId::Hdel:
        case NotifyEventId::Zadd:
        case NotifyEventId::Zincr:
        case NotifyEventId::Zrem:
        case NotifyEventId::Zremrangebyrank:
        case NotifyEventId::Zremrangebyscore:
        case NotifyEventId::Zremrangebylex:
        case NotifyEventId::Zpopmin:
        case NotifyEventId::Zpopmax:
        case NotifyEventId::Zrangestore:
        case NotifyEventId::Zunionstore:
        case NotifyEventId::Zinterstore:
        case NotifyEventId::Zdiffstore:
        case NotifyEventId::Geosearchstore:
        case NotifyEventId::Georadiusstore:
        case NotifyEventId::Xadd:
        case NotifyEventId::Xdel:
        case NotifyEventId::Xtrim:
        case NotifyEventId::XgroupCreate:
        case NotifyEventId::XgroupDestroy:
        case NotifyEventId::XgroupCreateconsumer:
        case NotifyEventId::XgroupDelconsumer:
        case NotifyEventId::XgroupSetid:
        case NotifyEventId::Xsetid:
        case NotifyEventId::RenameFrom:
        case NotifyEventId::RenameTo:
        case NotifyEventId::MoveFrom:
        case NotifyEventId::MoveTo:
        case NotifyEventId::CopyTo:
        case NotifyEventId::Restore:
            return 4;
        case NotifyEventId::Hexpired:
            return 3;  // strictly before the del it may trigger
        case NotifyEventId::Expire:
        case NotifyEventId::Persist:
        case NotifyEventId::Hexpire:
        case NotifyEventId::Hpersist:
            return 6;
        case NotifyEventId::Del:
            return 8;
        case NotifyEventId::Evicted:
        case NotifyEventId::Keymiss:
            return 4;
    }
    return 4;
}

std::atomic<NotifyBatch*>* notify_special_slot(Op& carrier) {
    if (carrier.has_scatter_state()) return &carrier.scatter_state()->notify;
    if (carrier.has_blocking_state()) return &carrier.blocking_state()->notify;
    if (carrier.has_multi_state())
        return &static_cast<MultiExecState*>(carrier.multi_state())->notify;
    return nullptr;
}

NotifyBatch* notify_get_or_create_batch(Op& carrier);

// Handlers mostly walk their keys in argument order, so start at the last match of this command
// and wrap: n keys then cost n steps, not n * n. UINT32_MAX names a key outside the arguments.
uint32_t notify_key_arg_order(Shard& shard, const Op& source, Slice key) {
    auto* state = shard.notify_state_slot().get();
    const uint32_t argc = source.argc();
    const uint32_t hint = state && state->arg_source == &source ? state->arg_hint : 1;
    const uint32_t first = hint < argc ? hint : 1;
    for (uint32_t step = 0; step + 1 < argc; ++step) {
        const uint32_t i = first + step < argc ? first + step : first + step - argc + 1;
        if (!source.arg(i).key_mem_eq(key)) continue;
        if (state) {
            state->arg_source = &source;
            state->arg_hint = i;
        }
        return i;
    }
    return UINT32_MAX;
}

// RENAME, MOVE, COPY and the list moves change two keys, and Redis reports the changes in an order
// of its own, not key by key: the destination starts, then what happened to it or to the source.
// 0 for every other command and event.
uint32_t notify_move_order(const Op& source, NotifyEventId event) {
    const uint64_t moves = source.spec->flags & (CmdFlags::MovesKey | CmdFlags::MovesElement);
    if (!moves) return 0;
    switch (event) {
        case NotifyEventId::New:
            return 1;
        case NotifyEventId::Lpush:
        case NotifyEventId::Rpush:
        case NotifyEventId::RenameFrom:
        case NotifyEventId::MoveFrom:
            return 2;
        case NotifyEventId::Lpop:
        case NotifyEventId::Rpop:
        case NotifyEventId::RenameTo:
        case NotifyEventId::MoveTo:
        case NotifyEventId::CopyTo:
            return 3;
        case NotifyEventId::Del:
            return moves & CmdFlags::MovesElement ? 4 : 0;
        default:
            return 0;
    }
}

// Twice for every event that is heard, so in one piece.
std::string notify_channel(uint8_t route, uint8_t db, NotifyEventId event, Slice key) {
    const std::string_view name = route ? std::string_view(notify_event_name(event)) : key.sv();
    char head[32];
    char* end = std::ranges::copy(kEventHeads[route], head).out;
    end =
        std::ranges::copy(std::string_view("__:"), std::to_chars(end, std::end(head), db).ptr).out;
    std::string channel;
    channel.reserve(end - head + name.size());
    channel.append(head, end).append(name);
    return channel;
}

}  // namespace

bool notify_make_publication(uint8_t db, uint32_t routes, uint8_t route, NotifyEventId event_id,
                             Slice key, std::string& channel, std::string& message) {
    if (route == 0) {
        if (!(routes & NOTIFY_KEYSPACE)) return false;
        channel = notify_channel(0, db, event_id, key);
        message = notify_event_name(event_id);
        return true;
    }
    if (!(routes & NOTIFY_KEYEVENT)) return false;
    channel = notify_channel(1, db, event_id, key);
    message.assign(key.p, key.n);
    return true;
}

namespace {

// Which events somebody listens to. An event is recorded and published only if its channel has a
// subscriber or a pattern that matches it, so subscribers of other channels cost a write nothing.
// The homes enter a name before they answer its SUBSCRIBE: an event of a command that starts after
// that answer finds it. An exact channel is entered whole, a pattern under its literal beginning.
struct NotifyInterest {
    uint64_t exact = 0;
    std::map<std::string, uint64_t> patterns;  // pattern -> homes that hold it
};
PrefixTable<NotifyInterest> g_notify_interest[2];

// A positive answer for *every* key of a database. One bit per database number.
// Keyevent names never depend on the key. A keyspace pattern can cover the whole
// database if its literal part ends before the key and only a star follows.
// Learn under visit's lock. Removing a subscription holds all those locks, so it
// cannot miss a late learner. Adding one cannot invalidate a positive answer.
struct NotifyCoverage {
    static constexpr size_t bits = std::numeric_limits<uint64_t>::digits;
    std::atomic<uint64_t> databases[(UINT8_MAX + 1) / bits]{};
    static uint64_t bit(uint8_t db) { return uint64_t{1} << (db % bits); }
    bool heard(uint8_t db) const {
        return databases[db / bits].load(std::memory_order_acquire) & bit(db);
    }
    void learn(uint8_t db) { databases[db / bits].fetch_or(bit(db), std::memory_order_relaxed); }
    void clear() {
        for (auto& word : databases) word.store(0, std::memory_order_release);
    }
};
NotifyCoverage g_notify_space;
NotifyCoverage g_notify_events[UINT8_MAX + 1];  // indexed by NotifyEventId, a byte
}  // namespace

bool notify_any_interest() {
    return !g_notify_interest[0].empty() || !g_notify_interest[1].empty();
}

namespace {
[[gnu::noinline]] bool notify_heard(uint8_t route, uint8_t db, NotifyEventId event, Slice key) {
    auto& table = g_notify_interest[route];
    if (table.empty()) return false;
    auto& coverage = route ? g_notify_events[static_cast<uint8_t>(event)] : g_notify_space;
    if (coverage.heard(db)) return true;
    try {
        const std::string channel = notify_channel(route, db, event, key);
        const Slice name(channel.data(), static_cast<uint32_t>(channel.size()));
        bool heard = false;
        table.visit(channel, [&](size_t length, const NotifyInterest& interest) {
            heard =
                (interest.exact && length == channel.size()) ||
                std::ranges::any_of(interest.patterns, [&](const auto& entry) {
                    if (!route && length <= channel.size() - key.n &&
                        entry.first.size() == length + 1 && entry.first.back() == '*') {
                        coverage.learn(db);
                        return true;
                    }
                    return command_glob_match(
                        Slice(entry.first.data(), static_cast<uint32_t>(entry.first.size())), name);
                });
            if (heard && route) coverage.learn(db);
            return !heard;
        });
        return heard;
    } catch (const std::bad_alloc&) {
        return true;  // publishing to nobody is harmless
    }
}

// Subscription children take effect after data commit. Preserve their events
// even when the transaction will install the server's very first subscriber.
[[gnu::noinline]] bool notify_multi_subscriber(const Shard& shard) {
    const Op* carrier = shard.notify_carrier();
    return carrier && carrier->has_multi_state() &&
           static_cast<const MultiExecState*>(carrier->multi_state())->has_subscription;
}

// Take off the routes on which nobody would get this event.
[[gnu::noinline]] uint32_t notify_heard_routes(const Shard& shard, uint32_t routes, uint8_t db,
                                               NotifyEventId event, Slice key) {
    if (!(routes & NotifyBatch::kEvents) || notify_multi_subscriber(shard)) return routes;
    if ((routes & NOTIFY_KEYSPACE) && !notify_heard(0, db, event, key)) routes &= ~NOTIFY_KEYSPACE;
    if ((routes & NOTIFY_KEYEVENT) && !notify_heard(1, db, event, key)) routes &= ~NOTIFY_KEYEVENT;
    return routes;
}
}  // namespace

namespace {

// Would somebody get an event of this MSET?
bool notify_mset_heard(const Server& server, const Op& op) {
    const uint32_t mask = server.configured_notify_events();
    if (!(mask & NOTIFY_STRING)) return false;
    const auto heard = [&](uint32_t route, uint32_t arg) {
        return (mask & (route ? NOTIFY_KEYEVENT : NOTIFY_KEYSPACE)) &&
               notify_heard(route, op.db, NotifyEventId::Set, op.arg(arg));
    };
    if (heard(1, 1)) return true;  // one channel for the event, whatever the keys
    for (uint32_t arg = 1; arg < op.argc() && !g_notify_interest[0].empty(); arg += 2)
        if (heard(0, arg)) return true;
    return false;
}

}  // namespace

void notify_subscription(const std::string& name, bool pattern, bool added) {
    const size_t literal =
        pattern ? std::min(name.find_first_of("*?[\\"), name.size()) : name.size();
    const std::string_view head(name.data(), literal);
    for (uint8_t route = 0; route < 2; ++route) {
        const size_t common = std::min(literal, kEventHeads[route].size());
        // An exact channel is longer than the heads of all channels.
        if (head.substr(0, common) != kEventHeads[route].substr(0, common)) continue;
        if (!pattern && literal <= kEventHeads[route].size()) continue;
        g_notify_interest[route].change(std::string(head), [&](NotifyInterest& interest) {
            if (!pattern) {
                added ? ++interest.exact : --interest.exact;
            } else if (added) {
                ++interest.patterns[name];
            } else if (const auto held = interest.patterns.find(name); !--held->second) {
                interest.patterns.erase(held);
            }
            if (!added) {
                if (route)
                    for (auto& event : g_notify_events) event.clear();
                else
                    g_notify_space.clear();
            }
            return interest.exact || !interest.patterns.empty();
        });
    }
}

namespace {
constexpr uint64_t digits10(uint64_t value) {
    uint64_t digits = 1;
    while (value /= 10) ++digits;
    return digits;
}
// $<n>\r\n<bytes>\r\n
constexpr uint64_t bulk_bytes(uint64_t n) { return 1 + digits10(n) + 2 + n + 2; }
constexpr uint64_t kMessageHead = sizeof("*3\r\n$7\r\nmessage\r\n") - 1;
}  // namespace

uint64_t notify_event_bytes(uint8_t db, uint32_t routes, NotifyEventId event, Slice key) {
    const uint64_t name = std::strlen(notify_event_name(event));
    const uint64_t prefix = sizeof("__keyspace@__:") - 1 + digits10(db);  // __keyevent@ is as long
    uint64_t bytes = 0;
    if (routes & NOTIFY_KEYSPACE)
        bytes += kMessageHead + bulk_bytes(prefix + key.n) + bulk_bytes(name);
    if (routes & NOTIFY_KEYEVENT)
        bytes += kMessageHead + bulk_bytes(prefix + name) + bulk_bytes(key.n);
    return bytes;
}

uint64_t notify_tracking_bytes(Slice key) {
    return sizeof(">2\r\n$10\r\ninvalidate\r\n*1\r\n") - 1 + bulk_bytes(key.n);
}

std::shared_ptr<PubSubNotificationChain> notify_reserve_chain(
    Server& server, std::shared_ptr<PubSubNotificationChain> chain, NotifyTurn turn) {
    // Without an event the chain only has to keep the places of a unit that somebody is ahead of.
    if (chain->items.empty() && (!turn || turn.place()->after.empty())) return {};
    // What it takes in memory until its events have their place, wherever they wait: here, on their way or
    // held back at a home.
    chain->bytes = sizeof(PubSubNotificationChain) + sizeof(NotifyPlace);
    for (const auto& item : chain->items)
        chain->bytes += sizeof(PubSubNotificationItem) + sizeof(PubSubEvent) + kMessageHead +
                        bulk_bytes(item.channel.size()) + bulk_bytes(item.message.size());
    chain->turn = std::move(turn);
    chain->counted_by = &server;
    server.pubsub_notification_reserve(chain->items.size());
    return chain;
}

PubSubNotificationChain::~PubSubNotificationChain() {
    while (PubSubEvent* const link = arrived) {  // shutdown: a unit ahead has never moved
        arrived = link->next;
        delete link;
        server->pubsub_event_retired();
    }
    if (counted_by) counted_by->pubsub_notification_retire(items.size());
}

// ---- the order of the events (docs/design/keyspace-events.md) -------------------------------------------

// The last share is gone and the unit has not ended: its events were refused, dropped or never made.
// Whoever stands behind this unit knows those ahead of it only through it, so it keeps its places until
// they have ended.
void NotifyTurn::end() {
    NotifyPlace& unit = *place_;
    const ThreadCtx* self = blocking_bound_executor();
    IoLoop* loop = self ? static_cast<IoLoop*>(self->client_io_context()) : nullptr;
    if (loop && !unit.after.empty()) {
        unit.settle();
        try {
            auto chain = std::make_shared<PubSubNotificationChain>();
            unit.shares.store(1, std::memory_order_relaxed);
            chain->turn.place_ = std::move(place_);
            loop->pubsub_notification_enqueue(std::move(chain));
            return;
        } catch (const std::bad_alloc&) {
            // The order goes the way of the events: nobody may wait for ever.
        }
    }
    auto followers = unit.move(NotifyPlace::kEnded);
    if (loop) {
        loop->pubsub_notification_release(std::move(followers));
        return;
    }
    // The workers have stopped and nobody sends these. Each can hold up others: one after the other.
    static thread_local PubSubChainList dropped;
    static thread_local bool dropping = false;
    while (followers) {
        auto next = std::move(followers->next);
        dropped.push(std::exchange(followers, std::move(next)));
    }
    if (std::exchange(dropping, true)) return;
    while (dropped.first) dropped.pop();
    dropping = false;
}

namespace {

// The unit's event of a key takes its place: in the step that makes the change, or while the unit still
// keeps everybody else from the key. False: another unit already stands behind this one, and the last
// unit of the key could be behind that. Then the event has no place in the line of its key.
bool notify_take_place(const std::shared_ptr<NotifyPlace>& unit, Server::NotifyLine& line,
                       uint64_t hash) {  // under its lock
    line.clear_ended();
    const auto [last, first_of_key] = line.last.try_emplace(hash, unit);
    if (first_of_key || last->second == unit) return true;
    if (last->second->at() != NotifyPlace::kEnded && !unit->follow(last->second)) return false;
    last->second = unit;
    return true;
}
bool notify_take_place(Server& server, const std::shared_ptr<NotifyPlace>& unit, uint64_t hash) {
    auto& line = server.notify_line(hash);
    std::lock_guard<std::mutex> lock(line.mutex);
    return notify_take_place(unit, line, hash);
}

// The place of the unit whose events this batch holds. The caller has its mutex.
const std::shared_ptr<NotifyPlace>& notify_unit(NotifyBatch& batch) {
    if (!batch.turn) batch.turn = NotifyTurn(now_ticks());
    return batch.turn.place();
}

bool notify_mset(const Op& carrier) {
    if (!carrier.has_scatter_state()) return false;
    const ScatterState& state = *carrier.scatter_state();
    return state.kind == Kind::Mset && state.atomic_write;
}
// Such a unit has its places when everything is installed and nothing decided: an MSET, because its ticket
// says what it comes before, and a script over several shards, because it runs before it changes a key,
// which can lapse meanwhile.
bool notify_places_last(const Op& carrier) {
    return notify_mset(carrier) ||
           (carrier.has_scatter_state() && carrier.scatter_state()->kind == Kind::Script);
}

}  // namespace

// Whoever holds a batch may close lines, in the order of their shards, and nobody who has closed one
// asks for a batch.
NotifyHold::NotifyHold(Shard& shard, Op& carrier) : server_(*shard.server()) {
    if (NotifyBatch* batch = notify_get_or_create_batch(carrier)) {
        recording_ = std::unique_lock<std::mutex>(batch->mutex);
        try {
            unit_ = notify_unit(*batch);
        } catch (const std::bad_alloc&) {
        }
    }
    line_ = std::unique_lock<std::mutex>(server_.notify_line_of_shard(shard.id()).mutex);
}

void NotifyHold::place(uint64_t hash) {
    if (!unit_) return;
    try {
        (void)notify_take_place(unit_, server_.notify_line(hash), hash);
    } catch (const std::bad_alloc&) {
        // The event goes all the same, only its order is open.
    }
}

std::vector<std::unique_lock<std::mutex>> notify_place_mset(Server& server, ScatterState& state) {
    std::vector<std::unique_lock<std::mutex>> closed;
    Op& op = state.commit_client->rob().at(state.commit_op_id);
    // A batch before the decision holds the end of a lapsed value that the MSET has replaced.
    if (state.kind != Kind::Mset || !(op.spec->flags & CmdFlags::NotifySelected) ||
        state.aborted.load(std::memory_order_acquire) ||
        (!state.notify.load(std::memory_order_acquire) && !notify_mset_heard(server, op)))
        return closed;
    NotifyBatch* batch = notify_get_or_create_batch(op);
    if (!batch) return closed;
    std::lock_guard<std::mutex> recording(batch->mutex);
    try {
        const auto& unit = notify_unit(*batch);
        closed.reserve(state.nsub);
        for (uint32_t shard = 0; shard < state.shard_slots;
             ++shard)  // every MSET in the same order
            if (state.shard_groups[shard] != UINT16_MAX)
                closed.emplace_back(server.notify_line_of_shard(shard).mutex);
        for (uint32_t i = 0; i < state.key_count; ++i)
            (void)notify_take_place(unit, server.notify_line(state.keys[i].hash),
                                    state.keys[i].hash);
    } catch (const std::bad_alloc&) {
        // The events go all the same, only their order is open.
    }
    return closed;
}

// `chain` is a message, or a stage of a command: it comes behind all events of this connection that are
// still on their way.
void notify_behind_connection(Client& client, PubSubNotificationChain& chain) {
    const auto& ahead = client.events_ahead();
    if (!ahead) return;
    const auto behind = [&](const std::shared_ptr<NotifyPlace>& first) {
        if (!first || first->at() == NotifyPlace::kEnded) return;
        if (!chain.turn) chain.turn = NotifyTurn(now_ticks());
        (void)chain.turn.place()->follow(first);
    };
    try {
        behind(ahead->sure);
        if (!kStrictBuild)
            for (const auto& entry : ahead->pending)
                if (entry.place != ahead->sure) behind(entry.place);
    } catch (const std::bad_alloc&) {
        // Sent all the same, only the order is open.
    }
}

void notify_place_script(Server& server, ScatterState& state) {
    NotifyBatch* const batch = state.notify.load(std::memory_order_acquire);
    if (!batch || !batch->turn) return;
    std::lock_guard<std::mutex> recording(batch->mutex);
    try {
        for (const NotifyRecordImpl& record : batch->records(batch->total))
            if ((record.routes & NotifyBatch::kEvents) && record.event != NotifyEventId::Keymiss)
                (void)notify_take_place(server, batch->turn.place(),
                                        FlatStore::hash_key(record.key));
    } catch (const std::bad_alloc&) {
        // The events go all the same, only their order is open.
    }
}

// ---- one root's records ------------------------------------------------------------------------

NotifyBatch* notify_lost_batch() {
    static NotifyBatch lost;
    return &lost;
}

void NotifyBatch::open(const Server& server) {
    if (std::exchange(opened, true)) return;
    limit = server.pubsub_hard_limit();
}

void NotifyBatch::drop_events(NotifyRecordImpl& record) {
    ++dropped[record.physical];
    dropped_bytes[record.physical] +=
        notify_event_bytes(record.db, record.routes, record.event, record.key);
    record.routes &= ~kEvents;
}

void NotifyBatch::append(NotifyRecordImpl&& record) {
    if (record.routes & NOTIFY_TRACKING) {
        const uint64_t bytes = notify_tracking_bytes(record.key);
        if (!tracking_lost && limit && bytes > limit - tracking_bytes) lose_tracking();
        if (tracking_lost)
            record.routes &= ~NOTIFY_TRACKING;
        else
            tracking_bytes += bytes;
    }
    if ((record.routes & kEvents) && cut_ && record.position() >= *cut_) drop_events(record);
    if (!record.routes) return;
    const uint64_t bytes = notify_event_bytes(record.db, record.routes, record.event, record.key);
    const bool is_physical = record.physical;
    if (inline_size < std::size(inline_records))
        inline_records[inline_size++] = std::move(record);
    else
        spill.push_back(std::move(record));
    ++total;
    physical += is_physical;
    event_bytes += bytes;
    if (bytes) bound_events();
}

// Keep the longest prefix of whole events that fits. The records arrive in any order, so the
// latest kept event leaves first, and nothing at or after a dropped one is taken again.
void NotifyBatch::bound_events() {
    const auto heap = [this] { return records(heaped_); };
    if (trimmed_) {
        // The new event is the last record. Records behind the heap only invalidate.
        if (heaped_ != total - 1) std::swap(at(heaped_), at(total - 1));
        ++heaped_;
        std::ranges::push_heap(heap(), {}, &NotifyRecordImpl::position);
    } else {
        if (!limit || event_bytes <= limit) return;
        trimmed_ = true;
        for (uint32_t i = 0; i < total; ++i) {
            if (!(at(i).routes & kEvents)) continue;
            if (i != heaped_) std::swap(at(i), at(heaped_));
            ++heaped_;
        }
        std::ranges::make_heap(heap(), {}, &NotifyRecordImpl::position);
    }
    while (event_bytes > limit) {
        std::ranges::pop_heap(heap(), {}, &NotifyRecordImpl::position);
        NotifyRecordImpl& last = at(--heaped_);
        cut_ = last.position();
        event_bytes -= notify_event_bytes(last.db, last.routes, last.event, last.key);
        drop_events(last);
        if (last.routes) continue;
        physical -= last.physical;
        if (heaped_ != total - 1) last = std::move(at(total - 1));
        if (spill.empty())
            inline_records[--inline_size] = {};
        else
            spill.pop_back();
        --total;
    }
}

// Drop the records that publish nothing any more. The others keep their relative order, and
// the kept events their heap: every one of them still has a route.
void NotifyBatch::compact() {
    uint32_t kept = 0;
    for (uint32_t i = 0; i < total; ++i) {
        if (!at(i).routes) {
            physical -= at(i).physical;
            continue;
        }
        if (kept != i) at(kept) = std::move(at(i));
        ++kept;
    }
    for (uint32_t i = kept; i < inline_size; ++i) inline_records[i] = {};
    spill.resize(kept > inline_size ? kept - inline_size : 0);
    inline_size = std::min(inline_size, kept);
    total = kept;
}

void NotifyBatch::lose_tracking() {
    tracking_lost = true;
    tracking_bytes = 0;
    for (uint32_t i = 0; i < total; ++i) at(i).routes &= ~NOTIFY_TRACKING;
    compact();
}

// Every fragment has joined. The physical deletions happened and stay; the rest never committed.
void NotifyBatch::discard_speculative() {
    event_bytes = tracking_bytes = 0;
    dropped[0] = dropped_bytes[0] = 0;
    trimmed_ = false;
    heaped_ = 0;
    cut_.reset();
    for (uint32_t i = 0; i < total; ++i) {
        auto& record = at(i);
        if (!record.physical) record.routes = 0;
        if (record.routes & NOTIFY_TRACKING) tracking_bytes += notify_tracking_bytes(record.key);
        event_bytes += notify_event_bytes(record.db, record.routes, record.event, record.key);
    }
    compact();
    joined = indexed = false;
    last_write.clear();
    published = 0;
}

namespace {

// Null when this root has no batch, because the allocation failed now or earlier. Its slot then
// names notify_lost_batch(), so retirement still owes every tracking client a flush.
NotifyBatch* notify_get_or_create_batch(Op& carrier) {
    const auto allocate = [] {
        auto* batch = new (std::nothrow) NotifyBatch;
        return batch ? batch : notify_lost_batch();
    };
    NotifyBatch* batch = nullptr;
    if (auto* slot = notify_special_slot(carrier)) {
        batch = slot->load(std::memory_order_acquire);
        if (!batch) {
            NotifyBatch* created = allocate();
            if (slot->compare_exchange_strong(batch, created, std::memory_order_release,
                                              std::memory_order_acquire))
                batch = created;
            else
                notify_discard_batch(created);
        }
    } else if (carrier.has_notify_state()) {
        batch = static_cast<NotifyBatch*>(carrier.notify_state());
    } else {
        // Who prepares a write can come before its handler. A prepared value saves a copy, no more: it gives way.
        l4prebuild_discard_set(carrier);
        if (carrier.zc_ptr) std::abort();  // a borrowed GET and an event batch exclude each other
        batch = allocate();
        carrier.attach_notify_state(batch);
    }
    return batch == notify_lost_batch() ? nullptr : batch;
}

uint8_t notify_db(const Op& source, Slice key) {
    return key.ns == source.physical_db ? source.db : source.target_db;
}

// Record one event of `source` in the root's batch. The caller holds its mutex. False when no
// storage was left for it, or when a reap finds no place in the line of its key. `behind` places the
// event after every argument.
bool notify_append(Shard& shard, Op& source, const Op& carrier, NotifyBatch& batch, uint32_t routes,
                   NotifyEventId event, Slice key, bool physical, bool behind) {
    Server& server = *shard.server();
    batch.open(server);
    const uint32_t arg = notify_key_arg_order(shard, source, key);
    NotifyRecordImpl record;
    record.order = {shard.notify_order_base(), shard.notify_call(source),
                    behind ? source.argc() : arg, notify_event_priority(event)};
    // Whoever moves a key or an element looks both keys up before it changes one.
    constexpr uint64_t reaps_first =
        CmdFlags::ReapsFirst | CmdFlags::MovesKey | CmdFlags::MovesElement;
    if (event == NotifyEventId::Expired && (source.spec->flags & reaps_first)) {
        record.order.arg = 0;
        record.order.rank = arg;
    } else if (const uint32_t place = notify_move_order(source, event)) {
        record.order.arg = 1;
        record.order.rank = place;
    }
    record.fragment = shard.id();
    record.sequence = batch.next_sequence++;
    record.routes = routes;
    record.event = event;
    record.physical = physical;
    record.db = notify_db(source, key);
    const uint64_t before = batch.total;
    try {
        if (&carrier == &source && arg != UINT32_MAX) {
            record.key = source.arg(arg);  // the argv outlives the batch
        } else {
            auto* copy = static_cast<char*>(::operator new(size_t{key.n} + 1));
            record.owned.reset(copy);
            std::memcpy(copy, key.p, key.n);
            record.key = Slice(copy, key.n, key.ns);
        }
        // A miss is no change, and a command that has missed can park for as long as it likes.
        if ((routes & NotifyBatch::kEvents) && event != NotifyEventId::Keymiss) {
            const auto& unit = notify_unit(batch);
            const bool placed = !notify_places_last(carrier) &&
                                notify_take_place(server, unit, FlatStore::hash_key(key));
            // A reap is over at once, whatever becomes of its command: it can be a unit of its own.
            if (!placed && physical) return false;
        }
        batch.append(std::move(record));
    } catch (const std::bad_alloc&) {
        return false;
    }
    // A dropped tail takes back the count of the records it removes.
    server.notify_event_fired(batch.total - before);
    return true;
}

}  // namespace

void notify_open_root(Shard& shard) {
    if (!shard.notify_mask() || !shard.server() || !shard.notify_carrier()) return;
    if (NotifyBatch* batch = notify_get_or_create_batch(*shard.notify_carrier())) {
        std::lock_guard<std::mutex> lock(batch->mutex);
        batch->open(*shard.server());
    }
}

void notify_monitor_script(Shard& shard, Op& parent, Op& nested, uint64_t multi_order) {
    if (!shard.server() || !shard.server()->climon_monitors() ||
        command_metadata_skip_monitor(nested))
        return;
    Op* carrier = shard.notify_carrier();
    NotifyBatch* batch = notify_get_or_create_batch(carrier ? *carrier : parent);
    if (!batch) throw std::bad_alloc();
    std::lock_guard<std::mutex> lock(batch->mutex);
    batch->monitor_lines.push_back({multi_order, climon_monitor_script_format(nested)});
}

void notify_execute_enter(Shard& shard, Op& carrier, Op& source, uint64_t order_base) {
    shard.set_notify_context(&carrier, &source, order_base);
}

void notify_execute_source(Shard& shard, Op& source, uint64_t order_base) {
    shard.set_notify_context(shard.notify_carrier(), &source, order_base);
}

void notify_execute_leave(Shard& shard) { shard.set_notify_context(nullptr, nullptr, 0); }

NotifyExecutionScope::~NotifyExecutionScope() {
    if (!shard_) return;
    if (carrier_)
        shard_->set_notify_context(carrier_, source_, order_base_);
    else
        notify_execute_leave(*shard_);
}

void notify_execute_handler(Shard& shard, Op& op, void (*handler)(Shard&, Op&)) {
    Op* carrier = shard.notify_carrier();
    Op* prior_source = shard.notify_source();
    const uint64_t order_base = shard.notify_order_base();
    if (carrier)
        notify_execute_source(shard, op, order_base);
    else
        notify_execute_enter(shard, op, op);
    handler(shard, op);
    if (carrier)
        shard.set_notify_context(carrier, prior_source, order_base);
    else
        notify_execute_leave(shard);
}

void notify_bind_flat_store(FlatStore* store, FlatNotifySink* sink) {
    try {
        g_notify_flat_sinks.push_back(sink);
        store->bind_notify(static_cast<uint16_t>(g_notify_flat_sinks.size()));
    } catch (const std::bad_alloc&) {
    }
}

namespace {
void notify_flat_emit_unattributed(void*, uint32_t, NotifyEventId, Slice);

FlatNotifySink* notify_flat_sink(uint16_t binding, uint32_t cls) {
    FlatNotifySink* sink = binding ? g_notify_flat_sinks[binding - 1] : nullptr;
    return sink && sink->enabled && sink->enabled(sink->context, cls) && sink->emit ? sink
                                                                                    : nullptr;
}
}

void notify_flat_store_emit(const FlatStore* store, uint32_t cls, NotifyEventId event, Slice key) {
    FlatNotifySink* sink = notify_flat_sink(store->notify_binding(), cls);
    if (!sink) return;
    // Only the production sink has a Shard context. Preserve opaque
    // custom observers (including serverless expiry witnesses).
    if (sink->emit == notify_flat_emit)
        notify_flat_emit_unattributed(sink->context, cls, event, key);
    else
        sink->emit(sink->context, cls, event, key);
}

void notify_flat_store_reap(uint16_t binding, Slice key) {
    if (FlatNotifySink* sink = notify_flat_sink(binding, NOTIFY_EXPIRED))
        sink->emit(sink->context, NOTIFY_EXPIRED, NotifyEventId::Expired, key);
}

void notify_state_over(Shard& shard, Op* source, uint64_t hash, Slice key, const KvObj* state) {
    if (!shard.store().atomic_end_untold(hash, key, state)) return;
    owner_increment(shard.stats().expired);
    if (source) notify_record(shard, *source, NOTIFY_EXPIRED, NotifyEventId::Expired, key);
}
void notify_displaced(Shard& shard, Op* source, uint64_t hash, Slice key, KvObj* in_table) {
    notify_state_over(shard, source, hash, key,
                      shard.store().atomic_ended_before(hash, key, in_table));
}
// The key ends here, for an MSET without claims is not refused. Its own events have their place with its
// ticket only, and an MSET before it can cover the state meanwhile. That one has its place when it has its
// ticket, so behind the place of this event the question has a sure answer.
void notify_mset_displaced(Shard& shard, void* prepared, uint64_t hash, Slice key,
                           KvObj* in_table) {
    FlatStore& store = shard.store();
    if (__builtin_expect(!store.deadline_elapsed(hash, in_table, shard.now_ms()), true)) return;
    const KvObj* const state = store.atomic_state_before(hash, key, in_table);
    if (!store.atomic_end_untold(hash, key, state)) return;
    auto& slot = shard.notify_state_slot();
    const size_t before = slot ? slot->keyless.size() : 0;
    (void)notify_record_keyless(shard, NOTIFY_EXPIRED, NotifyEventId::Expired, key);
    if (store.atomic_state_before(hash, key, in_table) != state) {
        if (slot && slot->keyless.size() > before) slot->keyless.pop_back();
        return;
    }
    store.atomic_note_told(prepared);
    owner_increment(shard.stats().expired);
}

bool notify_record_slow(Shard& shard, Op& source, uint32_t routes, uint32_t cls,
                        NotifyEventId event, Slice key) {
    (void)cls;
    Server* server = shard.server();
    if (!server) return false;
    if (!(routes & NOTIFY_TRACKING) && !notify_any_interest() && !notify_multi_subscriber(shard))
        return false;
    routes = notify_heard_routes(shard, routes, notify_db(source, key), event, key);
    if (!routes) return false;
    Op* carrier = shard.notify_carrier();
    if (!carrier) carrier = &source;
    NotifyBatch* batch = notify_get_or_create_batch(*carrier);
    const auto lost_event = [&] {
        if (routes & NotifyBatch::kEvents)
            server->notify_event_dropped(1, notify_event_bytes(source.db, routes, event, key));
        return false;
    };
    if (!batch) return lost_event();

    std::lock_guard<std::mutex> lock(batch->mutex);
    // STORE reads its sources before deleting/replacing the destination. Keep
    // destination mutation events after source keymiss even in owner-parallel gathers.
    const bool store_tail =
        event != NotifyEventId::Keymiss && (source.spec->flags & CmdFlags::StoreResult);
    if (notify_append(shard, source, *carrier, *batch, routes, event, key, false, store_tail))
        return true;
    // The write commits either way. A keyspace event may be lost and is counted. An
    // invalidation may not: this root now owes the tracking clients a flush.
    if (routes & NOTIFY_TRACKING) batch->lose_tracking();
    return lost_event();
}

namespace {

enum class NotifyPhysicalResult { Nothing, Recorded, Fallback };

// A by-name deletion is already physical. Allocation/cap failures use the old
// keyless route without counting a drop or observing SAVE a second time.
NotifyPhysicalResult notify_record_physical_slow(Shard& shard, Op& source, uint32_t routes,
                                                 uint32_t cls, NotifyEventId event, Slice key) {
    (void)cls;
    Server* server = shard.server();
    if (!server) return NotifyPhysicalResult::Nothing;
    if (!(routes & NOTIFY_TRACKING) && !notify_any_interest() && !notify_multi_subscriber(shard))
        return NotifyPhysicalResult::Nothing;
    routes = notify_heard_routes(shard, routes, notify_db(source, key), event, key);
    if (!routes) return NotifyPhysicalResult::Nothing;
    Op* carrier = shard.notify_carrier();
    if (!carrier) carrier = &source;
    NotifyBatch* batch;
    try {
        batch = notify_get_or_create_batch(*carrier);
    } catch (const std::bad_alloc&) {
        return NotifyPhysicalResult::Fallback;
    }
    if (!batch) return NotifyPhysicalResult::Fallback;

    std::lock_guard<std::mutex> lock(batch->mutex);
    return notify_append(shard, source, *carrier, *batch, routes, event, key, true, false)
               ? NotifyPhysicalResult::Recorded
               : NotifyPhysicalResult::Fallback;
}

void notify_record_physical(Shard& shard, Op& source, uint32_t cls, Slice key) {
    // Workbench expiry is speculative just like its other effects. It must be
    // discarded on validation failure, rather than survive as a physical reap.
    if (shard.server() && &shard.server()->shard(shard.id()) != &shard) {
        notify_record(shard, source, cls, NotifyEventId::Expired, key);
        return;
    }
    shard.watch_physical_delete(key, true);
    const uint32_t mask = shard.notify_mask();
    const bool observed = (mask & NOTIFY_OBSERVERS) && (NOTIFY_ALL & cls);
    if (!(mask & cls) && !observed) return;
    if (observed && (mask & NOTIFY_SAVE)) shard.note_save_change();
    const uint32_t routes = notify_routes_for_class(mask, cls);
    if (!routes) return;
    if (notify_record_physical_slow(shard, source, routes, cls, NotifyEventId::Expired, key) ==
        NotifyPhysicalResult::Fallback)
        notify_record_keyless_slow(shard, routes, cls, NotifyEventId::Expired, key);
}

}  // namespace

bool notify_record_keyless_slow(Shard& shard, uint32_t routes, uint32_t cls, NotifyEventId event,
                                Slice key) {
    (void)cls;
    Server* server = shard.server();
    if (!server) return false;
    const uint8_t db = server->databases().logical(key.ns);
    if ((routes & NOTIFY_KEYSPACE) && !notify_heard(0, db, event, key)) routes &= ~NOTIFY_KEYSPACE;
    if ((routes & NOTIFY_KEYEVENT) && !notify_heard(1, db, event, key)) routes &= ~NOTIFY_KEYEVENT;
    if (!routes) return false;
    auto& slot = shard.notify_state_slot();
    // One reap is a root of its own: only its own size can drop it.
    const auto lost_event = [&] {
        if (!(routes & NotifyBatch::kEvents)) return;
        server->notify_event_dropped(1, notify_event_bytes(db, routes, event, key));
        routes &= ~NotifyBatch::kEvents;
    };
    auto overflow = [&] {
        // Pub/sub is bounded and may lose events; cache coherence may not.
        // Coalesce the tracking record into an allocation-free pending
        // whole-cache invalidation, retried until every current IO accepts it.
        lost_event();
        if (!(routes & NOTIFY_TRACKING)) return false;
        shard.owe_tracking_flush(true);
        shard.notify_output_created();
        server->notify_event_fired();
        return true;
    };
    if (!slot) slot.reset(new (std::nothrow) NotifyShardState);
    if (!slot) return overflow();
    if (const uint64_t limit = server->pubsub_hard_limit()) {
        if (notify_event_bytes(db, routes, event, key) > limit) lost_event();
        if ((routes & NOTIFY_TRACKING) && notify_tracking_bytes(key) > limit) return overflow();
        if (!routes) return false;
    }
    try {
        NotifyOut out;
        out.routes = routes;
        out.event = event;
        out.db = db;
        out.key.assign(key.p, key.n);
        if (routes & NotifyBatch::kEvents) {
            out.turn = NotifyTurn(now_ticks());
            const auto& unit = out.turn.place();
            // First, while nobody can stand behind this one.
            if (slot->last && slot->last->at() != NotifyPlace::kEnded)
                (void)unit->follow(slot->last);
            slot->last = out.turn.place();
            (void)notify_take_place(*server, unit, FlatStore::hash_key(key));
            unit->settle();
        }
        slot->keyless.push_back(std::move(out));
    } catch (const std::bad_alloc&) {
        return overflow();
    }
    shard.notify_output_created();
    server->notify_event_fired();
    return true;
}

void notify_overwrite_expiry(Shard& shard, uint64_t expired_before, Slice key) {
    // NotPossible returns before memory admission can expire unrelated keys.
    // Only the named lookup can advance this owner-local physical counter.
    // A registered store has reported that lookup's reap already.
    if (!shard.store().notify_binding() && shard.stats().expired != expired_before)
        notify_flat_emit(&shard, NOTIFY_EXPIRED, NotifyEventId::Expired, key);
}

// Cold STORE/RENAME image deletion. A source RENAME deletion suppresses del;
// STORE observes whether dbDelete removed a physical resident, even if elapsed.
void notify_erase_image(Shard& shard, uint64_t hash, Slice key, bool suppress_del) {
    Op* source = shard.notify_source();
    if (suppress_del) {
        if (shard.store().erase_resident(hash, key) && source &&
            (source->spec->flags & CmdFlags::StoreResult))
            notify_record(shard, *source, NOTIFY_GENERIC, NotifyEventId::Del, key);
    } else {
        shard.store_erase<true>(hash, key);
    }
}

bool notify_flat_enabled(void* context, uint32_t cls) {
    auto& shard = *static_cast<Shard*>(context);
    // WATCH and the log want to know of every change, whoever has subscribed to what.
    if ((shard.has_watches() || log_effect_wanted()) && (cls & (NOTIFY_ALL | NOTIFY_NEW)))
        return true;
    const uint32_t mask = shard.notify_mask();
    const bool observed = (mask & NOTIFY_OBSERVERS) && (NOTIFY_ALL & cls);
    if (!(mask & cls) && !observed) return false;
    if (observed && (mask & NOTIFY_SAVE)) return true;
    const uint32_t routes = notify_routes_for_class(mask, cls);
    if (!routes) return false;
    Server* server = shard.server();
    if (!server) return false;
    // Tracking invalidation needs the expiry/eviction observers even with nobody subscribed.
    return (routes & NOTIFY_TRACKING) != 0 || notify_any_interest() ||
           notify_multi_subscriber(shard);
}

// The flat lookup receives the actual argv Slice, including its identity and namespace.
// Recover the read/write lookup flavour here, after the notification mask has admitted a
// keymiss. A command's Write flag is insufficient: these commands read their sources and
// write their destination. Pointer identity distinguishes even COPY k k and BITOP OR k k;
// comparing key bytes would incorrectly notify the destination lookup too. Keeping this
// classification in the observer leaves both clean handlers and the disarmed gate untouched.
bool notify_keymiss_read_lookup(const Op& source, Slice key) {
    if (!source.spec) return false;
    if ((source.spec->flags & CmdFlags::Readonly) && !(source.spec->flags & CmdFlags::Write))
        return true;
    const Slice name = source.cmd_name();
    uint32_t first, end = source.argc();
    if (name.eq_icase("getset") || name.eq_icase("getdel") || name.eq_icase("getex")) {
        first = 1;
        end = std::min(end, 2u);
    } else if (name.eq_icase("set")) {
        // Parsing already succeeded before this lookup. GET reads the old value
        // even when NX/XX will reject the write.
        bool get = false;
        for (uint32_t i = 3; i < end; ++i) get |= source.arg(i).eq_icase("get");
        if (!get) return false;
        first = 1;
        end = std::min(end, 2u);
    } else if (name.eq_icase("copy")) {
        // Redis rejects the same-object form before either lookup. The local gather may
        // already have probed both argv entries when it diagnoses that error.
        if (end >= 3 && source.arg(1).key_mem_eq(source.arg(2))) return false;
        first = 1;
        end = std::min(end, 2u);
    } else if (name.eq_icase("sort")) {
        first = 1;
        end = std::min(end, 2u);
    } else if (name.eq_icase("pfmerge"))
        first = 1;  // Redis reads the destination as one more source
    else if (name.eq_icase("sinterstore") || name.eq_icase("sunionstore") ||
             name.eq_icase("sdiffstore"))
        first = 2;
    else if (name.eq_icase("bitop"))
        first = 3;
    else if (name.eq_icase("zunionstore") || name.eq_icase("zinterstore") ||
             name.eq_icase("zdiffstore")) {
        first = 3;
        if (end < 3) return false;
        // The command parser has validated numkeys. Keep this observer's
        // bounded count independent of the hot scatter numeric parser too.
        uint32_t count = 0;
        for (char digit : source.arg(2)) {
            if (digit < '0' || digit > '9' || count > end) return false;
            count = count * 10 + static_cast<unsigned>(digit - '0');
        }
        end = std::min(end, 3 + count);
    } else
        return false;
    for (uint32_t arg = first; arg < end; ++arg) {
        const Slice candidate = source.arg(arg);
        if (candidate.p == key.p && candidate.n == key.n && candidate.ns == key.ns) return true;
    }
    return false;
}

namespace {

void notify_flat_emit_unattributed(void* context, uint32_t cls, NotifyEventId event, Slice key) {
    auto& shard = *static_cast<Shard*>(context);
    // Hexpired/Del raised by the active field-expire cycle have no originating command either, so
    // they take the same keyless route as key expiry rather than being dropped for want of a source.
    if (event == NotifyEventId::Expired || event == NotifyEventId::Evicted ||
        event == NotifyEventId::Hexpired ||
        (event == NotifyEventId::Del && !shard.notify_source())) {
        notify_record_keyless(shard, cls, event, key);
        return;
    }
    Op* source = shard.notify_source();
    if (event == NotifyEventId::Keymiss && (!source || !notify_keymiss_read_lookup(*source, key)))
        return;
    if (source) notify_record(shard, *source, cls, event, key);
}

}  // namespace

void notify_flat_emit(void* context, uint32_t cls, NotifyEventId event, Slice key) {
    auto& shard = *static_cast<Shard*>(context);
    // Only the by-name store sink reaches here. Maintenance/walk/eviction fire
    // points call notify_flat_emit_unattributed, even inside a running command.
    if (event == NotifyEventId::Expired) {
        if (Op* source = shard.notify_source()) {
            Op* carrier = shard.notify_carrier() ? shard.notify_carrier() : source;
            // A blocked command can retire much later: preserve prompt expiry.
            if (!carrier->has_blocking_state()) {
                notify_record_physical(shard, *source, cls, key);
                return;
            }
        }
    }
    notify_flat_emit_unattributed(context, cls, event, key);
}

uint32_t notify_ex_pass_entry(Server& server, Shard& shard, uint32_t producer, ThreadCtx& thread,
                              Ring& ring, LoopSignals& signals, uint32_t limit) {
    (void)thread;
    auto& slot = shard.notify_state_slot();
    uint32_t work = 0;
    shard.want_notify_room(false);
    if (shard.tracking_flush_owed()) {
        const ClimonIoMask io_mask = server.climon_tracking_io_mask();
        for (uint32_t io : server.placement().ifid_threads())
            if (io_mask.contains(io) &&
                !server.thread(io).post_tracking_flush(server.thread(producer), ring)) {
                shard.want_notify_room(true);
                return work;  // a full marker lane: ask all of them again once it has room
            }
        shard.owe_tracking_flush(false);
        server.tracking_flush_requested();
        ++work;
    }
    if (!slot || work >= limit) return work;
    // The control drain owes the captured prefix. Ordinary maintenance
    // can grant less, including a turn spent entirely on the flush above.
    const auto end = work + std::min<size_t>(limit - work, slot->keyless.size());
    while (work < end) {
        NotifyOut& out = slot->keyless.front();
        // Lane F: an expired or evicted key is an invalidation. Post it to the io owners that
        // hold this key; each finds its own clients. The executor never touches a Client
        // here -- only the same io-to-io transport pub/sub already uses.
        if (__builtin_expect((out.routes & NOTIFY_TRACKING) != 0, 0)) {
            if (!out.tracking_stamp) out.tracking_stamp = tracking_clock_commit();
            // Look the destinations up again on every retry: tracking clients and IO roles can
            // move while this record is parked. Repeating a delivered invalidation is
            // conservative; an old destination list can miss a newly registered reader.
            const ClimonIoMask io_mask =
                tracking_route(Slice(out.key.data(), static_cast<uint32_t>(out.key.size())));
            for (uint32_t io : server.placement().ifid_threads()) {
                if (!io_mask.contains(io)) continue;
                std::unique_ptr<PubSubEvent> invalidate;
                try {
                    invalidate = std::make_unique<PubSubEvent>();
                    invalidate->kind = PubSubEventKind::TrackingInvalidate;
                    invalidate->target_io = io;
                    invalidate->caller_id = 0;
                    invalidate->route_mask = io_mask;
                    invalidate->items.push_back(
                        PubSubEventItem{0, false, out.tracking_stamp, out.key});
                } catch (const std::bad_alloc&) {
                    return work;
                }
                invalidate->bytes = notify_tracking_bytes(
                    Slice(out.key.data(), static_cast<uint32_t>(out.key.size())));
                PubSubInbox& inbox = server.pubsub_inbox(io);
                const uint64_t limit = server.pubsub_room_limit();
                if (!inbox.reserve(invalidate->bytes, invalidate->bytes, limit))
                    return work;  // no room: keep the record, whose own queue is bounded too
                server.pubsub_event_created();
                if (!server.thread(io).post_pubsub_event_nonblocking(server.thread(producer),
                                                                     invalidate.get(), ring)) {
                    // Whoever waited for this room is called. A full lane means that its IO has
                    // entries to read, and it asks again in the pass that reads them.
                    const ClimonIoMask called = inbox.release(invalidate->bytes, limit);
                    for (uint32_t other : server.placement().ifid_threads())
                        if (called.contains(other))
                            (void)server.thread(other).post<Door::Client>(server.thread(producer),
                                                                          ring, nullptr);
                    server.pubsub_event_retired();
                    shard.want_notify_room(true);
                    return work;  // keep this target and the keyless record until there is room
                }
                invalidate.release();
            }
            out.routes &= ~NOTIFY_TRACKING;
        }
        // Each keyspace event below is a chain on its coordinator. While a full limit is under way from
        // there, wait here in the compact form. Nothing is dropped. What waits for another unit does not
        // count, because that can be this one.
        const auto& ios = server.placement().ifid_threads();
        const uint32_t coordinator = ios[producer % ios.size()];
        if (const uint64_t limit = server.pubsub_hard_limit();
            (out.routes & NotifyBatch::kEvents) && limit &&
            server.notify_going(coordinator).load(std::memory_order_relaxed) >= limit)
            return work;
        std::shared_ptr<PubSubNotificationChain> building;
        try {
            building = std::make_shared<PubSubNotificationChain>();
            building->items.reserve(2);
            for (uint8_t route = 0; route < 2; route++) {
                std::string channel, message;
                if (!notify_make_publication(
                        out.db, out.routes, route, out.event,
                        Slice(out.key.data(), static_cast<uint32_t>(out.key.size())), channel,
                        message))
                    continue;
                building->items.push_back(
                    PubSubNotificationItem{std::move(channel), std::move(message)});
            }
        } catch (const std::bad_alloc&) {
            return work;  // still queued, no event was dropped
        }
        std::shared_ptr<PubSubNotificationChain> chain;
        try {
            chain = notify_reserve_chain(server, std::move(building), out.turn);
        } catch (const std::bad_alloc&) {
            return work;  // still queued, no event was dropped
        }
        if (!chain) {
            // A tracking-only record has no pub/sub publication to make; its invalidation was
            // already posted above, so retiring it here is completion, not a drop.
            slot->keyless.pop_front();
            work++;
            continue;
        }
        auto* event = new (std::nothrow) PubSubEvent;
        if (!event) {
            return work;  // still queued, no event was dropped
        }
        event->kind = PubSubEventKind::NotificationEnqueue;
        event->notification = std::move(chain);
        server.pubsub_event_created();
        if (!server.thread(coordinator)
                 .post_pubsub_event_nonblocking(server.thread(producer), event, ring)) {
            server.pubsub_event_retired();
            delete event;
            shard.want_notify_room(true);
            return work;
        }
        slot->keyless.pop_front();
        work++;
    }
    return work;
}

namespace {

// Callers have joined the fragments before discarding. Compact without allocating
// or moving owned strings: every surviving key slice keeps its original lifetime.
// A lost invalidation may have been a physical reap, so its flush survives too.
NotifyBatch* notify_keep_physical(NotifyBatch* batch) {
    if (!batch || batch == notify_lost_batch()) return batch;
    std::unique_lock<std::mutex> lock(batch->mutex);
    if (batch->physical || batch->tracking_lost || batch->dropped[true]) {
        batch->discard_speculative();
        return batch;
    }
    lock.unlock();
    delete batch;
    return nullptr;
}

}  // namespace

namespace {
void notify_tracking_seal(NotifyBatch* batch) {
    // The byte count is zero exactly while no record invalidates a key.
    if (batch && !batch->tracking_stamp && batch->tracking_bytes)
        batch->tracking_stamp = tracking_clock_commit();
}
}

// This attempt is refused. What it has reaped is gone for good, and others can write those keys before
// the next attempt ends: its events are sent now, as a unit of their own.
void notify_discard_speculative(std::atomic<NotifyBatch*>& slot, uint64_t writer_id) {
    NotifyBatch* batch = notify_keep_physical(slot.exchange(nullptr, std::memory_order_acq_rel));
    if (!batch) return;
    const ThreadCtx* self = blocking_bound_executor();
    IoLoop* loop = self ? static_cast<IoLoop*>(self->client_io_context()) : nullptr;
    if (!loop) return slot.store(batch, std::memory_order_release);  // the next attempt sends them
    notify_tracking_seal(batch);
    notify_retire_batch_entry(*loop, batch, writer_id);
}

void notify_tracking_commit(Op& op) {
    NotifyBatch* batch = nullptr;
    if (auto* slot = notify_special_slot(op))
        batch = slot->load(std::memory_order_acquire);
    else if (op.has_notify_state())
        batch = static_cast<NotifyBatch*>(op.notify_state());
    notify_tracking_seal(batch);
}

// The mutex gives a producer-local order but its arrival order across
// fragments is not deterministic. A tie on program position goes to the lower shard.
void NotifyBatch::join() {
    if (joined) return;
    std::ranges::sort(records(total), {}, &NotifyRecordImpl::position);
    joined = true;
}

// Replay this child only. GET, SET, GET invalidates the intermediate result
// and keeps the last registration live.
void notify_tracking_multi_writes(IoLoop& loop, NotifyBatch* batch, uint64_t writer,
                                  uint64_t unit) {
    // Lost invalidations are covered by the flush at the end of the unit.
    if (!batch || !batch->tracking_stamp || batch->tracking_lost) return;
    try {
        for (const auto* record : batch->child(unit))
            if ((record->routes & NOTIFY_TRACKING) && record->event != NotifyEventId::Keymiss)
                loop.tracking_invalidate_local(record->key, writer, batch->tracking_stamp);
    } catch (const std::bad_alloc&) {
        batch->tracking_lost = true;
    }
}

uint64_t notify_tracking_read_stamp(NotifyBatch* batch, Slice key, uint64_t unit, uint64_t call) {
    // With an invalidation lost no order is known: the read enrolls below this unit.
    if (!batch || !batch->tracking_stamp || batch->tracking_lost) return 0;
    batch->join();
    if (!batch->indexed) {
        try {
            for (const auto* r : batch->range(0, batch->total)) {
                if ((r->routes & NOTIFY_TRACKING) && r->event != NotifyEventId::Keymiss)
                    batch->last_write[{r->key.ns, r->key.sv()}] = {r->order.unit, r->order.call};
            }
            batch->indexed = true;
        } catch (const std::bad_alloc&) {
            // Index failure cannot change what this read certifies.
            for (size_t i = batch->total; i; --i) {
                const auto& r = batch->at(i - 1);
                if ((r.routes & NOTIFY_TRACKING) && r.event != NotifyEventId::Keymiss &&
                    r.key.key_mem_eq(key))
                    return NotifyBatch::Point{r.order.unit, r.order.call} <=
                                   NotifyBatch::Point{unit, call}
                               ? batch->tracking_stamp
                               : 0;
            }
            return 0;
        }
    }
    const auto it = batch->last_write.find({key.ns, key.sv()});
    if (it == batch->last_write.end() || it->second > NotifyBatch::Point{unit, call}) return 0;
    return batch->tracking_stamp;
}

uint64_t notify_tracking_plain_stamp(Op& op, Slice key, uint64_t call) {
    NotifyBatch* batch = nullptr;
    if (op.has_scatter_state())
        batch = op.scatter_state()->notify.load(std::memory_order_acquire);
    else if (op.has_notify_state())
        batch = static_cast<NotifyBatch*>(op.notify_state());
    if (!batch) return 0;
    notify_tracking_seal(batch);
    return notify_tracking_read_stamp(batch, key, 0, call);
}

NotifyBatch* notify_take_batch(Op& op) {
    // Some asynchronous committers publish Done outside the ordinary owner epilogue.
    // At IO retirement all fragments and atomic publication have joined.
    notify_tracking_commit(op);
    if (op.has_multi_state()) {
        auto* multi = static_cast<MultiExecState*>(op.multi_state());
        if (multi->decision.aborted.load(std::memory_order_acquire) ||
            multi->watch_failed.load(std::memory_order_acquire)) {
            NotifyBatch* discarded = multi->notify.exchange(nullptr, std::memory_order_acq_rel);
            return notify_keep_physical(discarded);
        }
    }
    if (op.has_scatter_state()) {
        ScatterState* scatter = op.scatter_state();
        if ((scatter->atomic_write || scatter->atomic_apply || scatter->atomic_pop) &&
            scatter->aborted.load(std::memory_order_acquire)) {
            NotifyBatch* discarded = scatter->notify.exchange(nullptr, std::memory_order_acq_rel);
            return notify_keep_physical(discarded);
        }
    }
    if (auto* slot = notify_special_slot(op)) {
        NotifyBatch* batch = slot->load(std::memory_order_acquire);
        return batch ? slot->exchange(nullptr, std::memory_order_acq_rel) : nullptr;
    }
    if (!op.has_notify_state()) return nullptr;
    auto* batch = static_cast<NotifyBatch*>(op.notify_state());
    op.detach_notify_state();
    return batch;
}

void notify_shown_first([[maybe_unused]] Server& server, [[maybe_unused]] const Client& client,
                        [[maybe_unused]] const Op& op) {
#if !TOMO_STRICT_BUILD
    uint64_t ticket = client.seen();  // a command on one shard has noted its own there
    if (op.has_scatter_state())
        ticket = unit_ticket(server, op.scatter_state()->epoch);
    else if (op.has_multi_state())
        ticket =
            unit_ticket(server, static_cast<const MultiExecState*>(op.multi_state())->decision.epoch);
    else if (op.has_blocking_state())
        ticket = server.atomic_commit_drawn();
    server.atomic_commit_reach(ticket);
#endif
}

NotifyBatch* notify_take_shown(Server& server, const Client& client, Op& op) {
    NotifyBatch* batch = notify_take_batch(op);
    if (batch) notify_shown_first(server, client, op);
    return batch;
}

// What it sends lies in the mailboxes when this returns. The worker's own mail waits for the pass boundary,
// so a pass that retires many commands handles it once.
void notify_retire_batch_entry(IoLoop& loop, NotifyBatch* batch, uint64_t writer_id,
                               Client* client) {
    if (!batch) return;
    if (batch == notify_lost_batch()) {
        loop.tracking_request_flush();
        return;
    }
    const std::unique_ptr<NotifyBatch> owner(batch);
    try {
        loop.climon_monitor_script_deliver(writer_id, batch->monitor_lines);
    } catch (const std::bad_alloc&) {
        // MONITOR misses lines. The invalidations and events below are separate obligations.
    }
    batch->join();
    const auto records = batch->range(0, batch->total);
    // Lane F: CLIENT TRACKING rides the SAME observation. A record only carries the tracking
    // route while some connection has tracking on, so with the feature off this loop does not
    // exist at runtime -- records.empty() is the ordinary case and the routes test fails.
    if (__builtin_expect(loop.srv_->climon_armed() & Server::kClimonTracking, 0)) {
        try {
            std::vector<std::string> changed;
            for (const auto* record : records) {
                if (!(record->routes & NOTIFY_TRACKING) || (record->routes & NOTIFY_TRACKING_SENT))
                    continue;
                // A key MISS is not a value change; everything else that reaches a notification
                // fire point mutated or removed the key.
                if (record->event == NotifyEventId::Keymiss) continue;
                changed.emplace_back(record->key.p, record->key.n);
            }
            loop.tracking_broadcast_keys(changed, writer_id, batch->tracking_stamp);
        } catch (const std::bad_alloc&) {
            batch->tracking_lost = true;
        }
        if (batch->tracking_lost) loop.tracking_request_flush();
    }
    for (const bool physical : {false, true})
        if (batch->dropped[physical])
            loop.srv_->notify_event_dropped(batch->dropped[physical],
                                            batch->dropped_bytes[physical]);
    try {
        auto building = std::make_shared<PubSubNotificationChain>();
        building->items.reserve(records.size() * 2);
        for (const auto* record : records) {
            for (uint8_t route = 0; route < 2; route++) {
                std::string channel, message;
                if (!notify_make_publication(record->db, record->routes, route, record->event,
                                             record->key, channel, message))
                    continue;
                building->items.push_back(
                    PubSubNotificationItem{std::move(channel), std::move(message)});
            }
        }
        // Misses alone have no place yet, but the connection's later events come behind them.
        if (!batch->turn && !building->items.empty()) batch->turn = NotifyTurn(now_ticks());
        auto chain = notify_reserve_chain(*loop.srv_, std::move(building), std::move(batch->turn));
        // An empty pub/sub chain is successful tracking-only delivery.
        if (!chain) return;
        if (client && !chain->items.empty()) {
            // It comes behind the last unit of its connection that is sure to end, and so behind all such.
            // One that waits for somebody else is passed: in relaxed order a later command can take effect
            // first, and then that somebody can stand behind this one already. Strict order has no such case.
            auto& ahead = client->events_ahead();
            if (!ahead) ahead = std::make_unique<NotifyAhead>();
            const auto& unit = chain->turn.place();
            if (ahead->sure && ahead->sure->at() != NotifyPlace::kEnded)
                (void)unit->follow(ahead->sure);
            if (ahead->pending.size() >= ahead->clear_at) ahead->clear_ended();
            ahead->pending.push_back({unit, chain->items.size()});
            ahead->events += chain->items.size();
            if (unit->settle() || kStrictBuild) ahead->sure = unit;
        }
        loop.pubsub_notification_enqueue(std::move(chain));
    } catch (const std::bad_alloc&) {
        // Count only actual publication records on this failure path.
        for (const auto* record : records)
            if (record->routes & NotifyBatch::kEvents)
                loop.srv_->notify_event_dropped(
                    1, notify_event_bytes(record->db, record->routes, record->event, record->key));
    }
}

// Units of unrelated keys can end in any order. Collect them all at admission, and also on
// doubling the number still live after the last look. The latter bounds retained places even for a stream of read misses
// behind one slow unit, where no write ever asks for room.
void NotifyAhead::clear_ended() {
    std::erase_if(pending, [&](const Pending& entry) {
        if (entry.place->at() != NotifyPlace::kEnded) return false;
        events -= entry.events;
        return true;
    });
    clear_at = 2 * pending.size() + 1;
}

// Charge every publication of a retired command until the unit ends. No new write while a full
// window is out. Already admitted commands can finish, even if one of them alone fills the window.
bool IoLoop::notify_window_full(Client& client) {
    NotifyAhead& ahead = *client.events_ahead();
    if (ahead.held) return true;
    ahead.clear_ended();
    if (ahead.events < kRobWindow) return false;
    struct Hold {
        IoLoop* loop;
        std::shared_ptr<Client*> client;
    };
    try {
        // Follow the shortest prefix that leaves at most half a window. The callback runs
        // on this IO, even if the last unit ends on another home while we register.
        auto hold = std::make_shared<Hold>(Hold{this, std::make_shared<Client*>(&client)});
        auto chain = std::make_shared<PubSubNotificationChain>();
        chain->turn = NotifyTurn(now_ticks());
        size_t left = ahead.events;
        for (const auto& entry : ahead.pending) {
            if (left <= kRobWindow / 2) break;
            if (entry.place->at() != NotifyPlace::kEnded)
                (void)chain->turn.place()->follow(entry.place);
            left -= entry.events;
        }
        chain->completed = [](void* context) {
            const Hold& hold = *static_cast<Hold*>(context);
            Client* const client = *hold.client;
            if (!client || client->dead()) return;
            client->events_ahead()->held.reset();
            hold.loop->enqueue_serve(client);
            hold.loop->mark_active(client);
        };
        chain->completion = hold.get();
        ahead.held = hold->client;
        chain->completion_owner = std::move(hold);
        pubsub_notification_enqueue(std::move(chain));
        return ahead.held != nullptr;  // they can have ended meanwhile
    } catch (const std::bad_alloc&) {
        ahead.held.reset();
        return false;
    }
}

void notify_discard_batch(NotifyBatch* batch) {
    if (batch != notify_lost_batch()) delete batch;
}

void notify_abort_op(Op& op) {
    if (!op.has_notify_state()) return;
    auto* batch = static_cast<NotifyBatch*>(op.notify_state());
    op.detach_notify_state();
    notify_discard_batch(batch);
}

void notify_xshard_finished(Shard& shard, Op& op, ScatterState& state) {
    WorkError error = WorkError::None;
    if (first_error(state, error) || state.aborted.load(std::memory_order_acquire) ||
        state.final_reply == FinalReply::Work || state.final_reply == FinalReply::Internal ||
        state.final_reply == FinalReply::QueueFull ||
        state.final_reply == FinalReply::SortConversion)
        return;

    auto emit = [&](uint32_t cls, NotifyEventId event, uint32_t arg) {
        notify_record(shard, op, cls, event, op.arg(arg), false);
    };
    auto emit_atomic_new = [&](uint32_t image_pos, uint32_t arg, bool creates = true) {
        if (creates && state.atomic_apply && state.images && !state.images[image_pos].present)
            emit(NOTIFY_NEW, NotifyEventId::New, arg);
    };
    auto emit_replaced_new = [&](uint32_t arg) {
        if (state.atomic_apply || (state.images && state.images[1].present))
            emit(NOTIFY_NEW, NotifyEventId::New, arg);
    };
    switch (state.kind) {
        case Kind::Del:
        case Kind::Unlink:
            // Atomic deletes install tombstone records instead of calling FlatStore::erase(), so
            // their owner-side status vector is the only committed fire point. Plain scatter
            // already emitted through erase() and must not be duplicated here.
            if (state.atomic_write)
                for (uint32_t pos = 0; pos < state.key_count; pos++)
                    if (state.status[pos])
                        emit(NOTIFY_GENERIC, NotifyEventId::Del, state.keys[pos].arg);
            break;
        case Kind::Mset:
            for (uint32_t arg = 1; arg < op.argc(); arg += 2)
                emit(NOTIFY_STRING, NotifyEventId::Set, arg);
            break;
        case Kind::Msetnx:
            if (state.final_integer == 1)
                for (uint32_t arg = 1; arg < op.argc(); arg += 2)
                    emit(NOTIFY_STRING, NotifyEventId::Set, arg);
            break;
        case Kind::Rename:
            if (state.final_reply == FinalReply::Ok) {
                // Redis removes the old destination first, so the new name always starts a key.
                emit_replaced_new(2);
                emit(NOTIFY_GENERIC, NotifyEventId::RenameFrom, 1);
                emit(NOTIFY_GENERIC, NotifyEventId::RenameTo, 2);
            }
            break;
        case Kind::Renamenx:
            if (state.final_integer == 1) {
                emit_atomic_new(1, 2);
                emit(NOTIFY_GENERIC,
                     op.cmd_name().eq_icase("move") ? NotifyEventId::MoveFrom
                                                    : NotifyEventId::RenameFrom,
                     1);
                emit(NOTIFY_GENERIC,
                     op.cmd_name().eq_icase("move") ? NotifyEventId::MoveTo
                                                    : NotifyEventId::RenameTo,
                     2);
            }
            break;
        case Kind::Copy:
            if (state.final_integer == 1) {
                emit_replaced_new(2);
                emit(NOTIFY_GENERIC, NotifyEventId::CopyTo, 2);
            }
            break;
        case Kind::Smove:
            if (state.final_integer == 1 && !same_key(op)) {
                emit(NOTIFY_SET, NotifyEventId::Srem, 1);
                if (state.atomic_apply && state.apply && !state.apply[0].present)
                    emit(NOTIFY_GENERIC, NotifyEventId::Del, 1);
                if (!state.atomic_apply || state.hop2_count == 2) {
                    emit_atomic_new(1, 2);
                    emit(NOTIFY_SET, NotifyEventId::Sadd, 2);
                }
            }
            break;
        case Kind::Lmove:
        case Kind::Rpoplpush:
            if (state.final_reply == FinalReply::Bulk) {
                // As in Redis, the push of the destination comes before the pop.
                emit_atomic_new(1, 2, !same_key(op));
                emit(NOTIFY_LIST, state.to_left ? NotifyEventId::Lpush : NotifyEventId::Rpush, 2);
                emit(NOTIFY_LIST, state.from_left ? NotifyEventId::Lpop : NotifyEventId::Rpop, 1);
                if (state.atomic_apply && state.apply && !state.apply[0].present && !same_key(op))
                    emit(NOTIFY_GENERIC, NotifyEventId::Del, 1);
            }
            break;
        case Kind::Bitop:
            if (state.final_reply == FinalReply::Integer) {
                if (state.apply && state.apply[0].present) {
                    emit_atomic_new(0, 2);
                    emit(NOTIFY_STRING, NotifyEventId::Set, 2);
                } else if (state.atomic_apply && state.images && state.images[0].present)
                    emit(NOTIFY_GENERIC, NotifyEventId::Del, 2);
            }
            break;
        case Kind::Pfmerge:
            if (state.final_reply == FinalReply::Ok) {
                emit_atomic_new(0, 1);
                emit(NOTIFY_STRING, NotifyEventId::Pfadd, 1);
            }
            break;
        case Kind::Sinterstore:
        case Kind::Sunionstore:
        case Kind::Sdiffstore:
            if (state.final_reply == FinalReply::Integer) {
                if (state.apply && state.apply[0].present) {
                    emit_atomic_new(0, 1);
                    const NotifyEventId event =
                        state.kind == Kind::Sinterstore   ? NotifyEventId::Sinterstore
                        : state.kind == Kind::Sunionstore ? NotifyEventId::Sunionstore
                                                          : NotifyEventId::Sdiffstore;
                    emit(NOTIFY_SET, event, 1);
                } else if (state.atomic_apply && state.images && state.images[0].present) {
                    emit(NOTIFY_GENERIC, NotifyEventId::Del, 1);
                }
            }
            break;
        case Kind::Zunionstore:
        case Kind::Zinterstore:
        case Kind::Zdiffstore:
            if (state.final_reply == FinalReply::Integer) {
                if (state.apply && state.apply[0].present) {
                    emit_atomic_new(0, 1);
                    const NotifyEventId event =
                        state.kind == Kind::Zunionstore   ? NotifyEventId::Zunionstore
                        : state.kind == Kind::Zinterstore ? NotifyEventId::Zinterstore
                                                          : NotifyEventId::Zdiffstore;
                    emit(NOTIFY_ZSET, event, 1);
                } else if (state.atomic_apply && state.images && state.images[0].present) {
                    emit(NOTIFY_GENERIC, NotifyEventId::Del, 1);
                }
            }
            break;
        case Kind::Zrangestore:
            if (state.final_reply == FinalReply::Integer) {
                if (state.apply && state.apply[0].present) {
                    emit_atomic_new(0, 1);
                    emit(NOTIFY_ZSET, NotifyEventId::Zrangestore, 1);
                } else if (state.atomic_apply && state.images && state.images[0].present) {
                    emit(NOTIFY_GENERIC, NotifyEventId::Del, 1);
                }
            }
            break;
        case Kind::Geosearchstore:
        case Kind::Georadius:
        case Kind::Georadiusbymember:
            if (state.geo_store && state.final_reply == FinalReply::Integer) {
                if (state.apply && state.apply[0].present) {
                    emit_atomic_new(0, state.geo_destination_arg);
                    const NotifyEventId event = state.kind == Kind::Geosearchstore
                                                    ? NotifyEventId::Geosearchstore
                                                    : NotifyEventId::Georadiusstore;
                    emit(NOTIFY_ZSET, event, state.geo_destination_arg);
                } else if (state.atomic_apply && state.images && state.images[0].present) {
                    emit(NOTIFY_GENERIC, NotifyEventId::Del, state.geo_destination_arg);
                }
            }
            break;
        case Kind::Sort:
            if (state.sort_options.store && state.final_reply == FinalReply::Integer) {
                if (state.apply && state.apply[0].present) {
                    emit_atomic_new(0, state.sort_options.store_arg);
                    emit(NOTIFY_LIST, NotifyEventId::Sortstore, state.sort_options.store_arg);
                } else if (state.atomic_apply && state.images && state.images[0].present) {
                    emit(NOTIFY_GENERIC, NotifyEventId::Del, state.sort_options.store_arg);
                }
            }
            break;
        default:
            break;
    }
}

}  // namespace tomo
