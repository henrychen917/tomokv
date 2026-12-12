// notify.inc -- out-of-line keyspace-notification recording and publication.
// Textually included by xshard.cc after the scatter, blocking, and MULTI state definitions.

#include "notify_batch.h"

namespace tomo {

namespace {

constexpr uint32_t kNotifyBatchCap = 1024;
constexpr uint32_t kNotifyKeylessCap = 4096;
constexpr uint64_t kNotifyInflightCap = 65536;
constexpr uint32_t kNotifyKeylessPass = 32;

struct FlatStoreBinding {
    const FlatStore* store = nullptr;
    FlatNotifySink* sink = nullptr;
};

// Built before worker threads start, then immutable. The indirection is reached only after cron or
// eviction has already selected a real victim; keeping it out of FlatStore preserves both its size
// and every enclosing Shard offset.
std::vector<FlatStoreBinding> g_notify_flat_stores;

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

uint32_t notify_key_arg_order(const Shard& shard, const Op& source, Slice key) {
    for (uint32_t i = 1; i < source.argc(); i++)
        if (source.arg(i).key_mem_eq(key)) return shard.notify_order_base() + i * 16;
    return shard.notify_order_base() + 0x0ff0;
}

[[gnu::noinline]] bool notify_store_command(const Op& source) {
    // This observer must not add a caller to the hot scatter classifier: GCC
    // can change its inlining in GET/MGET routing when the caller count changes.
    const Slice name = source.cmd_name();
    return name.eq_icase("bitop") || name.eq_icase("sinterstore") || name.eq_icase("sunionstore") ||
           name.eq_icase("sdiffstore") || name.eq_icase("zunionstore") ||
           name.eq_icase("zinterstore") || name.eq_icase("zdiffstore") ||
           name.eq_icase("zrangestore") || name.eq_icase("sort") ||
           name.eq_icase("geosearchstore") || name.eq_icase("georadius") ||
           name.eq_icase("georadiusbymember");
}

std::string notify_keyspace_channel(Slice key, uint8_t db) {
    std::string channel = "__keyspace@" + std::to_string(db) + "__:";
    channel.append(key.p, key.n);
    return channel;
}

std::string notify_keyevent_channel(NotifyEventId event, uint8_t db) {
    std::string channel = "__keyevent@" + std::to_string(db) + "__:";
    channel += notify_event_name(event);
    return channel;
}

}  // namespace

bool notify_make_publication(uint8_t db, uint32_t routes, uint8_t route, NotifyEventId event_id,
                             Slice key, std::string& channel, std::string& message) {
    if (route == 0) {
        if (!(routes & NOTIFY_KEYSPACE)) return false;
        channel = notify_keyspace_channel(key, db);
        message = notify_event_name(event_id);
        return true;
    }
    if (!(routes & NOTIFY_KEYEVENT)) return false;
    channel = notify_keyevent_channel(event_id, db);
    message.assign(key.p, key.n);
    return true;
}

std::shared_ptr<PubSubNotificationChain> notify_reserve_chain(
    Server& server, std::unique_ptr<PubSubNotificationChain> chain,
    std::shared_ptr<NotifyExpiryCompletion> expiry_completion) {
    const uint64_t count = chain ? chain->items.size() : 0;
    if (!count || !server.pubsub_notification_reserve(count, kNotifyInflightCap)) return {};
    PubSubNotificationChain* raw = chain.release();
    // The shared_ptr constructor invokes this deleter even if its control block allocation fails.
    return std::shared_ptr<PubSubNotificationChain>(
        raw, [&server, count,
              completion = std::move(expiry_completion)](PubSubNotificationChain* owned) {
            delete owned;
            server.pubsub_notification_retire(count);
        });
}

namespace {

NotifyBatch* notify_get_or_create_batch(Op& carrier) {
    if (auto* slot = notify_special_slot(carrier)) {
        NotifyBatch* batch = slot->load(std::memory_order_acquire);
        if (batch) return batch;
        auto* created = new (std::nothrow) NotifyBatch;
        if (!created) return nullptr;
        if (!slot->compare_exchange_strong(batch, created, std::memory_order_release,
                                           std::memory_order_acquire)) {
            delete created;
            return batch;
        }
        return created;
    }
    if (carrier.has_notify_state()) return static_cast<NotifyBatch*>(carrier.notify_state());
    if (carrier.zc_ptr) std::abort();  // a borrowed GET and an event batch are mutually exclusive
    auto* batch = new (std::nothrow) NotifyBatch;
    if (batch) carrier.attach_notify_state(batch);
    return batch;
}

}  // namespace

void notify_monitor_script(Shard& shard, Op& parent, Op& nested, uint32_t multi_order) {
    if (!shard.server() || !shard.server()->climon_monitors() ||
        command_metadata_skip_monitor(nested))
        return;
    Op* carrier = shard.notify_carrier();
    NotifyBatch* batch = notify_get_or_create_batch(carrier ? *carrier : parent);
    if (!batch) throw std::bad_alloc();
    std::lock_guard<std::mutex> lock(batch->mutex);
    batch->monitor_lines.push_back({multi_order, climon_monitor_script_format(nested)});
}

void notify_execute_enter(Shard& shard, Op& carrier, Op& source, uint32_t order_base) {
    shard.set_notify_context(&carrier, &source, order_base);
}

void notify_execute_source(Shard& shard, Op& source, uint32_t order_base) {
    shard.set_notify_context(shard.notify_carrier(), &source, order_base);
}

void notify_execute_leave(Shard& shard) { shard.set_notify_context(nullptr, nullptr, 0); }

NotifyExecutionScope::NotifyExecutionScope(Shard& shard, Op* op, bool active, uint32_t order_base) {
    if (!active || !op) return;
    tracking_observe_read(shard, *op);
    shard_ = &shard;
    carrier_ = shard.notify_carrier();
    source_ = shard.notify_source();
    order_base_ = shard.notify_order_base();
    if (carrier_)
        notify_execute_source(shard, *op, order_base);
    else
        notify_execute_enter(shard, *op, *op, order_base);
}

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
    const uint32_t order_base = shard.notify_order_base();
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

void notify_bind_flat_store(const FlatStore* store, FlatNotifySink* sink) {
    try {
        g_notify_flat_stores.push_back(FlatStoreBinding{store, sink});
    } catch (const std::bad_alloc&) {
    }
}

namespace {
void notify_flat_emit_unattributed(void*, uint32_t, NotifyEventId, Slice);
}

void notify_flat_store_emit(const FlatStore* store, uint32_t cls, NotifyEventId event, Slice key) {
    for (const FlatStoreBinding& binding : g_notify_flat_stores) {
        if (binding.store != store) continue;
        FlatNotifySink* sink = binding.sink;
        if (sink && sink->enabled && sink->enabled(sink->context, cls) && sink->emit) {
            // Only the production sink has a Shard context. Preserve opaque
            // custom observers (including serverless expiry witnesses).
            if (sink->emit == notify_flat_emit)
                notify_flat_emit_unattributed(sink->context, cls, event, key);
            else
                sink->emit(sink->context, cls, event, key);
        }
        return;
    }
}

namespace {
// Subscription children take effect after data commit. Preserve their events
// even when the transaction will install the server's very first subscriber.
[[gnu::noinline]] bool notify_multi_subscriber(const Shard& shard) {
    const Op* carrier = shard.notify_carrier();
    return carrier && carrier->has_multi_state() &&
           static_cast<const MultiExecState*>(carrier->multi_state())->has_subscription;
}
}

bool notify_record_slow(Shard& shard, Op& source, uint32_t routes, uint32_t cls,
                        NotifyEventId event, Slice key) {
    (void)cls;
    Server* server = shard.server();
    if (!server) return false;
    if (!(routes & NOTIFY_TRACKING) && !server->pubsub_any_subscribers() &&
        !notify_multi_subscriber(shard))
        return false;
    Op* carrier = shard.notify_carrier();
    if (!carrier) carrier = &source;
    NotifyBatch* batch = notify_get_or_create_batch(*carrier);
    if (!batch) {
        server->notify_event_dropped();
        return false;
    }

    std::lock_guard<std::mutex> lock(batch->mutex);
    if (batch->total >= kNotifyBatchCap) {
        // CC9 permits loss of keyspace publications, never cache invalidations.
        // Retain the tracking route without adding another per-key lookup/copy.
        if (routes & (NOTIFY_KEYSPACE | NOTIFY_KEYEVENT)) server->notify_event_dropped();
        routes &= NOTIFY_TRACKING;
        if (!routes) return false;
    }
    Slice stable = key;
    bool pinned = false;
    for (uint32_t i = 1; i < carrier->argc(); i++) {
        if (carrier->arg(i).key_mem_eq(key)) {
            stable = carrier->arg(i);
            pinned = true;
            break;
        }
    }
    if (!pinned && carrier == &source) {
        for (uint32_t i = 1; i < source.argc(); i++) {
            if (source.arg(i).key_mem_eq(key)) {
                stable = source.arg(i);
                pinned = true;
                break;
            }
        }
    }
    if (!pinned) {
        try {
            batch->owned_keys.emplace_back(key.p, key.n);
            const std::string& owned = batch->owned_keys.back();
            stable = Slice(owned.data(), static_cast<uint32_t>(owned.size()), key.ns);
        } catch (const std::bad_alloc&) {
            server->notify_event_dropped();
            return false;
        }
    }

    NotifyRecordImpl record;
    // STORE reads its sources before deleting/replacing the destination. Keep
    // destination mutation events after source keymiss even in owner-parallel gathers.
    const bool store_tail = event != NotifyEventId::Keymiss && notify_store_command(source);
    record.order = (store_tail ? shard.notify_order_base() + source.argc() * 16
                               : notify_key_arg_order(shard, source, key)) +
                   notify_event_priority(event);
    record.sequence = batch->next_sequence++;
    record.routes = routes;
    if ((routes & (NOTIFY_KEYSPACE | NOTIFY_KEYEVENT)) && !server->pubsub_any_subscribers() &&
        !notify_multi_subscriber(shard))
        record.routes &= ~(NOTIFY_KEYSPACE | NOTIFY_KEYEVENT);
    record.event = event;
    record.db = key.ns == source.physical_db ? source.db : source.target_db;
    record.key = stable;
    try {
        if (batch->inline_size < 8)
            batch->inline_records[batch->inline_size++] = record;
        else
            batch->spill.push_back(record);
    } catch (const std::bad_alloc&) {
        server->notify_event_dropped();
        return false;
    }
    batch->total++;
    server->notify_event_fired();
    return true;
}

namespace {

enum class NotifyPhysicalResult { Nothing, Recorded, Fallback };

bool notify_expiry_waits_for_other_batch(Shard& shard, Op& source, Slice key) {
    auto& slot = shard.notify_state_slot();
    if (!slot) return false;
    for (auto it = slot->elapsed_sets.rbegin(); it != slot->elapsed_sets.rend(); ++it) {
        if (it->ns != key.ns || it->key != key.sv()) continue;
        if (it->after_set->load(std::memory_order_acquire)) return false;
        Op& carrier = shard.notify_carrier() ? *shard.notify_carrier() : source;
        NotifyBatch* batch = nullptr;
        if (auto* special = notify_special_slot(carrier))
            batch = special->load(std::memory_order_acquire);
        else if (carrier.has_notify_state())
            batch = static_cast<NotifyBatch*>(carrier.notify_state());
        if (batch) {
            std::lock_guard<std::mutex> lock(batch->mutex);
            if (batch->expiry_completion) {
                const auto& waiters = batch->expiry_completion->waiters;
                if (std::find(waiters.begin(), waiters.end(), it->after_set) != waiters.end())
                    return false;  // A nested read keeps its position inside this script.
            }
        }
        return true;
    }
    return false;
}

// A by-name deletion is already physical. Allocation/cap failures use the old
// keyless route without counting a drop or observing SAVE a second time.
NotifyPhysicalResult notify_record_physical_slow(Shard& shard, Op& source, uint32_t routes,
                                                 uint32_t cls, NotifyEventId event, Slice key) {
    (void)cls;
    Server* server = shard.server();
    if (!server) return NotifyPhysicalResult::Nothing;
    if (!(routes & NOTIFY_TRACKING) && !server->pubsub_any_subscribers() &&
        !notify_multi_subscriber(shard))
        return NotifyPhysicalResult::Nothing;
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
    if (batch->total >= kNotifyBatchCap) return NotifyPhysicalResult::Fallback;
    Slice stable = key;
    bool pinned = false;
    for (uint32_t i = 1; i < carrier->argc(); i++) {
        if (carrier->arg(i).key_mem_eq(key)) {
            stable = carrier->arg(i);
            pinned = true;
            break;
        }
    }
    if (!pinned && carrier == &source) {
        for (uint32_t i = 1; i < source.argc(); i++) {
            if (source.arg(i).key_mem_eq(key)) {
                stable = source.arg(i);
                pinned = true;
                break;
            }
        }
    }
    if (!pinned) {
        try {
            batch->owned_keys.emplace_back(key.p, key.n);
            const std::string& owned = batch->owned_keys.back();
            stable = Slice(owned.data(), static_cast<uint32_t>(owned.size()), key.ns);
        } catch (const std::bad_alloc&) {
            return NotifyPhysicalResult::Fallback;
        }
    }

    NotifyRecordImpl record;
    record.order = notify_key_arg_order(shard, source, key) + notify_event_priority(event);
    record.sequence = batch->next_sequence++;
    record.routes = routes;
    if ((routes & (NOTIFY_KEYSPACE | NOTIFY_KEYEVENT)) && !server->pubsub_any_subscribers() &&
        !notify_multi_subscriber(shard))
        record.routes &= ~(NOTIFY_KEYSPACE | NOTIFY_KEYEVENT);
    record.event = event;
    record.physical = true;
    record.db = key.ns == source.physical_db ? source.db : source.target_db;
    record.key = stable;
    try {
        if (batch->inline_size < 8)
            batch->inline_records[batch->inline_size++] = record;
        else
            batch->spill.push_back(record);
    } catch (const std::bad_alloc&) {
        return NotifyPhysicalResult::Fallback;
    }
    batch->total++;
    batch->physical++;
    server->notify_event_fired();
    return NotifyPhysicalResult::Recorded;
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
    // A different connection may reap after the writer has replied but before
    // its publications reach this subscriber. Honor the same causal fence as
    // maintenance expiry; the physical deletion and read have already finished.
    if (notify_expiry_waits_for_other_batch(shard, source, key)) {
        notify_record_keyless_slow(shard, routes, cls, NotifyEventId::Expired, key);
        return;
    }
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
    if (!server->pubsub_any_subscribers() && !(routes & NOTIFY_TRACKING)) return false;
    auto& slot = shard.notify_state_slot();
    if (!slot) {
        slot.reset(new (std::nothrow) NotifyShardState);
        if (!slot) {
            server->notify_event_dropped();
            return false;
        }
    }
    auto overflow = [&] {
        // Pub/sub is bounded and may lose events; cache coherence may not.
        // Coalesce excess tracking records into an allocation-free pending
        // whole-cache invalidation, retried until every current IO accepts it.
        if (routes & (NOTIFY_KEYSPACE | NOTIFY_KEYEVENT)) server->notify_event_dropped();
        if (!(routes & NOTIFY_TRACKING)) return false;
        slot->tracking_flush_pending = true;
        shard.notify_output_created();
        server->notify_event_fired();
        return true;
    };
    if (slot->keyless.size() >= kNotifyKeylessCap) return overflow();
    try {
        NotifyOut out;
        out.routes = routes;
        if (!server->pubsub_any_subscribers()) out.routes &= ~(NOTIFY_KEYSPACE | NOTIFY_KEYEVENT);
        out.event = event;
        out.db = server->databases().logical(key.ns);
        out.key.assign(key.p, key.n);
        if (event == NotifyEventId::Expired) {
            auto& pending = slot->elapsed_sets;
            for (auto it = pending.begin(); it != pending.end();) {
                const bool same = it->ns == key.ns && it->key == key.sv();
                if (same) out.after_set = it->after_set;
                if (same || it->after_set->load(std::memory_order_acquire))
                    it = pending.erase(it);
                else
                    ++it;
            }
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
    if (shard.stats().expired != expired_before)
        notify_flat_emit(&shard, NOTIFY_EXPIRED, NotifyEventId::Expired, key);
}

void notify_elapsed_set(Shard& shard, Op& op, Slice key) {
    // Private script state has no asynchronous expiry pass. Its by-name expiry
    // already joins the script's ordered, speculative notification batch.
    if (shard.server() && &shard.server()->shard(shard.id()) != &shard) return;
    // Only this already-elapsed value needs a causal edge to maintenance. The
    // value still expires through the usual owner cycle, with unchanged AOF,
    // SAVE, tracking-NOLOOP and expiry-counter semantics. Waiting delays only
    // publication of its keyless event, never data access or the physical reap.
    const uint32_t mask = shard.notify_mask();
    if (!(mask & NOTIFY_EXPIRED) || !(mask & (NOTIFY_STRING | NOTIFY_GENERIC)) ||
        !(mask & (NOTIFY_KEYSPACE | NOTIFY_KEYEVENT)) || !shard.server() ||
        !shard.server()->pubsub_any_subscribers())
        return;
    Op* carrier = shard.notify_carrier();
    if (!carrier) carrier = &op;
    auto& slot = shard.notify_state_slot();
    try {
        NotifyBatch* batch = notify_get_or_create_batch(*carrier);
        if (!batch) return;
        if (!slot) slot = std::make_unique<NotifyShardState>();
        auto& pending = slot->elapsed_sets;
        for (auto it = pending.begin(); it != pending.end();) {
            if (it->after_set->load(std::memory_order_acquire) ||
                (it->ns == key.ns && it->key == key.sv()))
                it = pending.erase(it);
            else
                ++it;
        }
        auto ready = std::make_shared<std::atomic<bool>>(false);
        std::lock_guard<std::mutex> lock(batch->mutex);
        if (!batch->expiry_completion)
            batch->expiry_completion = std::make_shared<NotifyExpiryCompletion>();
        batch->expiry_completion->waiters.push_back(ready);
        pending.push_back(NotifyPendingExpiry{std::string(key.p, key.n), key.ns, std::move(ready)});
    } catch (const std::bad_alloc&) {
        shard.server()->notify_event_dropped();
    }
}

namespace {

void notify_script_expiries(Shard& shard, Op& op, ScatterState& state, ShardGroup& group) {
    const uint32_t mask = shard.notify_mask();
    if (!(mask & NOTIFY_EXPIRED) || !(mask & (NOTIFY_KEYSPACE | NOTIFY_KEYEVENT)) ||
        !state.server->pubsub_any_subscribers())
        return;
    std::shared_ptr<std::atomic<bool>> ready;
    try {
        for (uint32_t i = 0; i < group.count; i++) {
            const uint32_t pos = state.key_order[group.begin + i];
            const ObjectImage& image = state.apply[pos];
            if (!image.present || image.expire_at_ms < 0) continue;
            auto& slot = shard.notify_state_slot();
            if (!ready) {
                NotifyBatch* batch = notify_get_or_create_batch(op);
                if (!batch) return;
                if (!slot) slot = std::make_unique<NotifyShardState>();
                // One cleanup and completion token per owner, not per key.
                // Future deadlines can pass while other APPLY owners finish.
                std::erase_if(slot->elapsed_sets, [](const auto& pending) {
                    return pending.after_set->load(std::memory_order_acquire);
                });
                ready = std::make_shared<std::atomic<bool>>(false);
                std::lock_guard<std::mutex> lock(batch->mutex);
                if (!batch->expiry_completion)
                    batch->expiry_completion = std::make_shared<NotifyExpiryCompletion>();
                batch->expiry_completion->waiters.push_back(ready);
            }
            const Slice key = op.arg(state.keys[pos].arg);
            slot->elapsed_sets.push_back(
                NotifyPendingExpiry{std::string(key.p, key.n), key.ns, ready});
        }
    } catch (const std::bad_alloc&) {
        state.server->notify_event_dropped();
    }
}

}  // namespace

// Cold STORE/RENAME image deletion. A source RENAME deletion suppresses del;
// STORE observes whether dbDelete removed a physical resident, even if elapsed.
void notify_erase_image(Shard& shard, uint64_t hash, Slice key, bool suppress_del) {
    Op* source = shard.notify_source();
    if (suppress_del) {
        if (shard.store().erase_resident(hash, key) && source && notify_store_command(*source))
            notify_record(shard, *source, NOTIFY_GENERIC, NotifyEventId::Del, key);
    } else {
        shard.store_erase<true>(hash, key);
    }
}

bool notify_flat_enabled(void* context, uint32_t cls) {
    auto& shard = *static_cast<Shard*>(context);
    if (shard.has_watches() && (cls & (NOTIFY_ALL | NOTIFY_NEW))) return true;
    const uint32_t mask = shard.notify_mask();
    const bool observed = (mask & NOTIFY_OBSERVERS) && (NOTIFY_ALL & cls);
    if (!(mask & cls) && !observed) return false;
    if (observed && (mask & NOTIFY_SAVE)) return true;
    const uint32_t routes = notify_routes_for_class(mask, cls);
    if (!routes) return false;
    Server* server = shard.server();
    if (!server) return false;
    // Tracking invalidation needs the expiry/eviction observers even with nobody subscribed.
    return (routes & NOTIFY_TRACKING) != 0 || server->pubsub_any_subscribers() ||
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
    } else if (name.eq_icase("sinterstore") || name.eq_icase("sunionstore") ||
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
                              Ring& ring, LoopSignals& signals) {
    (void)thread;
    auto& slot = shard.notify_state_slot();
    if (!slot) return 0;
    uint32_t work = 0;
    if (slot->tracking_flush_pending) {
        const ClimonIoMask io_mask = server.climon_tracking_io_mask();
        for (uint32_t io : server.placement().ifid_threads()) {
            if (!io_mask.contains(io)) continue;
            auto event = std::unique_ptr<PubSubEvent>(new (std::nothrow) PubSubEvent);
            if (!event) return work;
            event->kind = PubSubEventKind::TrackingFlush;
            event->target_io = io;
            event->route_mask = io_mask;
            server.pubsub_event_created();
            if (!server.thread(io).post_pubsub_event_nonblocking(producer, event.get(), ring,
                                                                 signals)) {
                server.pubsub_event_retired();
                return work;
            }
            event.release();
        }
        slot->tracking_flush_pending = false;
        ++work;
    }
    while (work < kNotifyKeylessPass && !slot->keyless.empty()) {
        NotifyOut& out = slot->keyless.front();
        if (out.after_set && !out.after_set->load(std::memory_order_acquire)) break;
        // Lane F: an expired or evicted key is an invalidation. Post it to every io owner that
        // holds tracking connections; each filters against its own table. The executor never
        // touches a Client here -- only the same io-to-io transport pub/sub already uses.
        if (__builtin_expect((out.routes & NOTIFY_TRACKING) != 0, 0)) {
            if (!out.tracking_stamp) out.tracking_stamp = tracking_clock_commit();
            // Re-sample destinations on every retry: tracking clients and IO roles can move
            // while this record is parked. Repeating a delivered invalidation is conservative;
            // remembering an old destination as complete can miss a newly migrated tracker.
            const ClimonIoMask io_mask = server.climon_tracking_io_mask();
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
                server.pubsub_event_created();
                if (!server.thread(io).post_pubsub_event_nonblocking(producer, invalidate.get(),
                                                                     ring, signals)) {
                    server.pubsub_event_retired();
                    return work;  // keep this target and the keyless record for the next pass
                }
                invalidate.release();
            }
            out.routes &= ~NOTIFY_TRACKING;
        }
        std::unique_ptr<PubSubNotificationChain> building;
        try {
            building = std::make_unique<PubSubNotificationChain>();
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
            server.notify_event_dropped();
            return work;
        }
        std::shared_ptr<PubSubNotificationChain> chain;
        try {
            chain = notify_reserve_chain(server, std::move(building));
        } catch (const std::bad_alloc&) {
            server.notify_event_dropped();
            return work;
        }
        if (!chain) {
            // A tracking-only record has no pub/sub publication to make; its invalidation was
            // already posted above, so retiring it here is completion, not a drop.
            if (out.routes & (NOTIFY_KEYSPACE | NOTIFY_KEYEVENT)) server.notify_event_dropped();
            slot->keyless.pop_front();
            work++;
            continue;
        }
        auto* event = new (std::nothrow) PubSubEvent;
        if (!event) {
            server.notify_event_dropped();
            return work;
        }
        event->kind = PubSubEventKind::NotificationEnqueue;
        event->notification = std::move(chain);
        const auto& ios = server.placement().ifid_threads();
        const uint32_t coordinator = ios[producer % ios.size()];
        server.pubsub_event_created();
        if (!server.thread(coordinator)
                 .post_pubsub_event_nonblocking(producer, event, ring, signals)) {
            server.pubsub_event_retired();
            delete event;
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
NotifyBatch* notify_keep_physical(NotifyBatch* batch) {
    if (!batch) return nullptr;
    if (!batch->physical) {
        delete batch;
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(batch->mutex);
    uint32_t kept = 0;
    auto keep = [&](const NotifyRecordImpl& record) {
        if (!record.physical) return;
        if (kept < 8)
            batch->inline_records[kept] = record;
        else
            batch->spill[kept - 8] = record;
        ++kept;
    };
    for (uint32_t i = 0; i < batch->inline_size; ++i) keep(batch->inline_records[i]);
    for (const auto& record : batch->spill) keep(record);
    batch->inline_size = std::min(kept, 8u);
    batch->spill.resize(kept > 8 ? kept - 8 : 0);
    batch->total = kept;
    return batch;
}

}  // namespace

void notify_discard_speculative(std::atomic<NotifyBatch*>& slot) {
    NotifyBatch* batch = slot.load(std::memory_order_acquire);
    if (batch) slot.store(notify_keep_physical(batch), std::memory_order_release);
}

namespace {
void notify_tracking_seal(NotifyBatch* batch) {
    if (!batch || batch->tracking_stamp) return;
    bool tracking = false;
    for (uint32_t i = 0; i < batch->inline_size; ++i)
        tracking |= (batch->inline_records[i].routes & NOTIFY_TRACKING) != 0;
    for (const auto& record : batch->spill) tracking |= (record.routes & NOTIFY_TRACKING) != 0;
    if (tracking) batch->tracking_stamp = tracking_clock_commit();
}
}

void notify_tracking_commit(Op& op) {
    NotifyBatch* batch = nullptr;
    if (auto* slot = notify_special_slot(op))
        batch = slot->load(std::memory_order_acquire);
    else if (op.has_notify_state())
        batch = static_cast<NotifyBatch*>(op.notify_state());
    notify_tracking_seal(batch);
}

// Replay the committed child's tracking effects before the following read
// enrolls. GET; SET; GET owes one invalidation and retains the last enrollment.
// The later whole-batch broadcast is idempotent at this publication stamp;
// remote IO owners still receive the normal transport exactly once.
void notify_tracking_multi_writes(IoLoop& loop, NotifyBatch* batch, uint64_t writer,
                                  uint32_t order) {
    if (!batch || !batch->tracking_stamp) return;
    const auto apply = [&](const NotifyRecordImpl& record) {
        if (!(record.routes & NOTIFY_TRACKING) || record.event == NotifyEventId::Keymiss ||
            record.order < order || record.order - order >= 0x10000u)
            return;
        loop.tracking_invalidate_local(record.key, writer, batch->tracking_stamp);
    };
    for (uint32_t i = 0; i < batch->inline_size; ++i) apply(batch->inline_records[i]);
    for (const auto& record : batch->spill) apply(record);
}

uint64_t notify_tracking_read_stamp(NotifyBatch* batch, Slice key, uint32_t order) {
    if (!batch || !batch->tracking_stamp) return 0;
    bool before = false, after = false;
    const auto inspect = [&](const NotifyRecordImpl& record) {
        if (!(record.routes & NOTIFY_TRACKING) || record.event == NotifyEventId::Keymiss ||
            !record.key.key_mem_eq(key))
            return;
        // Passive expiry during this read precedes the returned observation.
        before |= record.order < order + 0x10000u;
        after |= record.order >= order + 0x10000u;
    };
    for (uint32_t i = 0; i < batch->inline_size; ++i) inspect(batch->inline_records[i]);
    for (const auto& record : batch->spill) inspect(record);
    // A read of our own earlier write includes that publication. A later
    // mutation in the same EXEC must still invalidate its intermediate result.
    return before && !after ? batch->tracking_stamp : 0;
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

void notify_retire_batch_entry(IoLoop& loop, NotifyBatch* batch, uint64_t writer_id) {
    if (!batch) return;
    std::vector<NotifyRecordImpl> records;
    try {
        // The issuing IO already fed EVAL/FCALL before dispatch. Retiring its
        // script lines here preserves that order through the same IO inboxes,
        // including cross-owner scripts and EXEC children.
        loop.climon_monitor_script_deliver(writer_id, batch->monitor_lines);
        records.reserve(batch->total);
        for (uint32_t i = 0; i < batch->inline_size; i++)
            records.push_back(batch->inline_records[i]);
        records.insert(records.end(), batch->spill.begin(), batch->spill.end());
        std::stable_sort(records.begin(), records.end(), [](const auto& lhs, const auto& rhs) {
            return lhs.order < rhs.order || (lhs.order == rhs.order && lhs.sequence < rhs.sequence);
        });
        // Lane F: CLIENT TRACKING rides the SAME observation. A record only carries the tracking
        // route while some connection has tracking on, so with the feature off this loop does not
        // exist at runtime -- records.empty() is the ordinary case and the routes test fails.
        if (__builtin_expect(loop.srv_->climon_armed() & Server::kClimonTracking, 0)) {
            std::vector<std::string> changed;
            for (const NotifyRecordImpl& record : records) {
                if (!(record.routes & NOTIFY_TRACKING) || (record.routes & NOTIFY_TRACKING_SENT)) continue;
                // A key MISS is not a value change; everything else that reaches a notification
                // fire point mutated or removed the key.
                if (record.event == NotifyEventId::Keymiss) continue;
                changed.emplace_back(record.key.p, record.key.n);
            }
            loop.tracking_broadcast_keys(changed, writer_id, batch->tracking_stamp);
        }
        auto building = std::make_unique<PubSubNotificationChain>();
        building->items.reserve(records.size() * 2);
        for (const NotifyRecordImpl& record : records) {
            for (uint8_t route = 0; route < 2; route++) {
                std::string channel, message;
                if (!notify_make_publication(record.db, record.routes, route, record.event,
                                             record.key, channel, message))
                    continue;
                building->items.push_back(
                    PubSubNotificationItem{std::move(channel), std::move(message)});
            }
        }
        auto chain = notify_reserve_chain(*loop.srv_, std::move(building),
                                          std::move(batch->expiry_completion));
        if (!chain) {
            // An empty pub/sub chain is successful tracking-only delivery.
            // Count only actual publication records on this failure path;
            // successful publication keeps its existing work unchanged.
            const uint32_t dropped = static_cast<uint32_t>(
                std::count_if(records.begin(), records.end(), [](const NotifyRecordImpl& record) {
                    return record.routes & (NOTIFY_KEYSPACE | NOTIFY_KEYEVENT);
                }));
            if (dropped) loop.srv_->notify_event_dropped(dropped);
            delete batch;
            return;
        }
        loop.pubsub_notification_enqueue(std::move(chain));
        loop.pubsub_drain_events();
    } catch (const std::bad_alloc&) {
        loop.srv_->notify_event_dropped(
            records.size() < batch->total ? batch->total - records.size() : 1);
    }
    delete batch;
}

void notify_discard_batch(NotifyBatch* batch) { delete batch; }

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
                emit(NOTIFY_GENERIC, NotifyEventId::RenameFrom, 1);
                emit_atomic_new(1, 2);
                emit(NOTIFY_GENERIC, NotifyEventId::RenameTo, 2);
            }
            break;
        case Kind::Renamenx:
            if (state.final_integer == 1) {
                emit(NOTIFY_GENERIC,
                     op.cmd_name().eq_icase("move") ? NotifyEventId::MoveFrom
                                                    : NotifyEventId::RenameFrom,
                     1);
                emit_atomic_new(1, 2);
                emit(NOTIFY_GENERIC,
                     op.cmd_name().eq_icase("move") ? NotifyEventId::MoveTo
                                                    : NotifyEventId::RenameTo,
                     2);
            }
            break;
        case Kind::Copy:
            if (state.final_integer == 1) {
                emit_atomic_new(1, 2);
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
                emit(NOTIFY_LIST, state.from_left ? NotifyEventId::Lpop : NotifyEventId::Rpop, 1);
                if (state.atomic_apply && state.apply && !state.apply[0].present && !same_key(op))
                    emit(NOTIFY_GENERIC, NotifyEventId::Del, 1);
                emit_atomic_new(1, 2, !same_key(op));
                emit(NOTIFY_LIST, state.to_left ? NotifyEventId::Lpush : NotifyEventId::Rpush, 2);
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
