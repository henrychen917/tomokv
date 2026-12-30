// t_stream_groups.cc -- Redis-compatible stream consumer groups and stream metadata.
//
// Every structure below is reached through StreamVal::groups and is created only by XGROUP.
// The stream and this cold state remain owned by one executor shard at all times.
#include "command.h"
#include "t_stream.h"
#include "stream_pending.h"
#include "notify.h"
#include "blocking.h"
#include "../core/shard.h"
#include "../exec/op.h"
#include "../net/resp.h"
#include "../snapshot/format.h"
#include "../store/kvobj.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <new>
#include <string>
#include <utility>
#include <vector>

namespace tomo {
void reply_maxmemory_oom(Op& op);
namespace {

// Redis dirties consumer metadata and emits its keyspace event, but does not
// signalModifiedKey: creating a consumer must not invalidate tracked reads.
// A parked XREADGROUP has no retiring Op yet, so it uses the keyless route.
void notify_implicit_consumer(Shard& shard, Op* source, Slice key) {
    const uint32_t mask = shard.notify_mask();
    if (mask & NOTIFY_SAVE) shard.note_save_change();
    const uint32_t routes = notify_routes_for_class(mask, NOTIFY_STREAM) & ~NOTIFY_TRACKING;
    if (!routes) return;
    if (source)
        notify_record_slow(shard, *source, routes, NOTIFY_STREAM,
                           NotifyEventId::XgroupCreateconsumer, key);
    else
        notify_record_keyless_slow(shard, routes, NOTIFY_STREAM,
                                   NotifyEventId::XgroupCreateconsumer, key);
}

int id_compare(const StreamID& a, const StreamID& b) {
    if (a.ms != b.ms) return a.ms < b.ms ? -1 : 1;
    if (a.seq != b.seq) return a.seq < b.seq ? -1 : 1;
    return 0;
}

struct IdLess {
    bool operator()(const StreamID& a, const StreamID& b) const { return id_compare(a, b) < 0; }
};

// Numeric OPTIONS take string2ll's canonical spelling: no '+', no leading zeroes, no "-0". Stream
// IDs have a grammar of their own (stream_parse_id).
bool parse_i64_option(Slice input, int64_t& value) {
    if (!input.n || input.n > 20) return false;
    uint32_t i = 0;
    bool negative = false;
    if (input.p[0] == '-') {
        negative = true;
        i = 1;
    }
    if (i >= input.n) return false;
    if (input.p[i] == '0') {
        if (negative || i + 1 != input.n) return false;
        value = 0;
        return true;
    }
    if (input.p[i] < '1' || input.p[i] > '9') return false;
    uint64_t magnitude = 0;
    const uint64_t limit = negative ? (uint64_t{1} << 63) : uint64_t{INT64_MAX};
    for (; i < input.n; i++) {
        const char ch = input.p[i];
        if (ch < '0' || ch > '9') return false;
        const uint32_t digit = static_cast<uint32_t>(ch - '0');
        if (magnitude > (limit - digit) / 10) return false;
        magnitude = magnitude * 10 + digit;
    }
    value = negative
                ? (magnitude == (uint64_t{1} << 63) ? INT64_MIN : -static_cast<int64_t>(magnitude))
                : static_cast<int64_t>(magnitude);
    return true;
}

void invalid_id(Op& op) {
    reply_err(op.sink(), "ERR Invalid stream ID specified as stream command argument");
}

template <typename Sink>
void reply_id_to(Sink& sink, const StreamID& id) {
    char text[41];
    uint32_t length = u64_to_dec(text, id.ms);
    text[length++] = '-';
    length += u64_to_dec(text + length, id.seq);
    reply_bulk(sink, Slice(text, length));
}

void reply_id(Op& op, const StreamID& id) {
    auto sink = op.sink();
    reply_id_to(sink, id);
}

// The rows and each consumer's index of its own rows are in stream_pending.h. Every change of
// `pending` goes with the same change of the index of the row's consumer: erase_pending and
// GroupEdit::commit below, and the loader of a saved group.
using PendingMap = std::map<StreamID, StreamPending, IdLess>;
using ConsumerMap = std::map<std::string, StreamConsumer, std::less<>>;
static_assert(std::is_same_v<PendingMap::value_type, StreamPendingRow> &&
              std::is_same_v<ConsumerMap::value_type, StreamConsumerRow>);

struct StreamGroup {
    StreamGroup() = default;
    StreamGroup(StreamGroup&&) = default;
    StreamGroup(const StreamGroup&) = delete;
    StreamID last_delivered{};
    int64_t entries_read = -1;
    ConsumerMap consumers;
    PendingMap pending;
};

struct StreamGroups {
    std::map<std::string, StreamGroup, std::less<>> groups;
    uint64_t bytes_ = good_size(sizeof(StreamGroups));

    void note_insert(uint64_t bytes) { bytes_ += bytes; }
    void note_delete(uint64_t bytes) { bytes_ -= bytes; }
};

// The release build uses libstdc++. Its map allocates one red-black
// tree node per entry, including the key, value and tree links.
template <class Map>
size_t map_entry_bytes() {
    return good_size(sizeof(std::_Rb_tree_node<typename Map::value_type>));
}

uint64_t consumer_allocation_bytes(const std::string& name) {
    return map_entry_bytes<ConsumerMap>() + string_heap_bytes(name);
}

uint64_t pending_allocation_bytes() { return map_entry_bytes<PendingMap>(); }

uint64_t group_allocation_bytes(const std::string& name, const StreamGroup& group) {
    uint64_t bytes = map_entry_bytes<decltype(StreamGroups::groups)>() + string_heap_bytes(name);
    for (const auto& [consumer_name, consumer] : group.consumers) {
        (void)consumer;
        bytes += consumer_allocation_bytes(consumer_name);
    }
    bytes += group.pending.size() * pending_allocation_bytes();
    return bytes;
}

uint64_t recompute_groups_allocation_bytes(const StreamGroups& groups) {
    uint64_t bytes = good_size(sizeof(StreamGroups));
    for (const auto& [name, group] : groups.groups) bytes += group_allocation_bytes(name, group);
    return bytes;
}

StreamVal* stream_value(KvObj* object) {
    if (!object || static_cast<Type>(object->type) != Type::Stream ||
        static_cast<Enc>(object->enc) != Enc::Extern)
        return nullptr;
    return static_cast<StreamVal*>(object->external_ptr());
}

StreamGroups* groups_of(KvObj* object) {
    StreamVal* stream = stream_value(object);
    return stream ? static_cast<StreamGroups*>(stream->groups) : nullptr;
}

StreamGroup* find_group(KvObj* object, Slice name) {
    StreamGroups* groups = groups_of(object);
    if (!groups) return nullptr;
    const auto it = groups->groups.find(std::string_view(name.p, name.n));
    return it == groups->groups.end() ? nullptr : &it->second;
}

bool ensure_group_container(StreamVal& stream, StreamGroups*& groups) {
    groups = static_cast<StreamGroups*>(stream.groups);
    if (groups) return true;
    groups = new (std::nothrow) StreamGroups;
    if (!groups) return false;
    stream.groups = groups;
    return true;
}

void maybe_release_groups(StreamVal& stream) {
    auto* groups = static_cast<StreamGroups*>(stream.groups);
    if (groups && groups->groups.empty()) {
        delete groups;
        stream.groups = nullptr;
    }
}

void reply_nogroup(Op& op, Slice key, Slice group, bool xreadgroup = false) {
    std::string message = "NOGROUP No such key '";
    message.append(key.p, key.n);
    message += "' or consumer group '";
    message.append(group.p, group.n);
    message += xreadgroup ? "' in XREADGROUP with GROUP option" : "'";
    reply_err(op.sink(), message.data(), message.size());
}

void reply_nogroup_subcommand(Op& op, Slice key, Slice group) {
    std::string message = "NOGROUP No such consumer group '";
    message.append(group.p, group.n);
    message += "' for key name '";
    message.append(key.p, key.n);
    message += "'";
    reply_err(op.sink(), message.data(), message.size());
}

void reply_entry(Op& op, const StreamOwnedEntry& entry, bool tombstone_null) {
    reply_array_header(op.sink(), 2);
    reply_id(op, entry.id);
    if (entry.deleted && tombstone_null) {
        reply_null_array(op.sink(), op.resp3());
        return;
    }
    reply_array_header(op.sink(), entry.fields.size() * 2);
    for (size_t i = 0; i < entry.fields.size(); i++) {
        reply_bulk(op.sink(), Slice(entry.fields[i].data(), entry.fields[i].size()));
        reply_bulk(op.sink(), Slice(entry.values[i].data(), entry.values[i].size()));
    }
}

void reply_stream_entries(Op& op, Slice key, const std::vector<StreamOwnedEntry>& entries,
                          bool tombstone_null) {
    if (op.resp3())
        reply_map_header(op.sink(), 1, true);
    else
        reply_array_header(op.sink(), 1);
    if (!op.resp3()) reply_array_header(op.sink(), 2);
    reply_bulk(op.sink(), key);
    reply_array_header(op.sink(), entries.size());
    for (const StreamOwnedEntry& entry : entries) reply_entry(op, entry, tombstone_null);
}

void erase_pending(StreamGroups& groups, StreamGroup& group, PendingMap::iterator pending) {
    pending->second.consumer->second.pending.erase(&*pending);
    groups.note_delete(pending_allocation_bytes());
    group.pending.erase(pending);
}

// Stage only touched IDs. The existing group and the consumer's times
// stay unchanged through decoding, memory admission and all allocations.
// Pending rows can refer to a detached consumer: commit transfers its map
// node first. A null consumer in the delta denotes a deletion.
struct GroupEdit {
    struct Limit {};
    FlatStore& store;
    KvObj* object;
    StreamGroup& live;
    ConsumerMap fresh;
    PendingMap changes;
    // The consumer of this command: a node of the live map, or of `fresh` until commit hands it
    // over. Its address is final either way.
    StreamConsumerRow* mine;
    struct {
        int64_t seen_time, active_time;
    } consumer;
    StreamID cursor;
    int64_t entries_read;
    bool created;
    uint64_t growth = 0;
    uint64_t released = 0;

    // One uninterrupted owner turn. The old rows stay charged while
    // staging, so even an update needs room for its detached node. The
    // protected key cannot be selected for eviction by its own admission.
    void reserve(size_t rows) const {
        if (store.maxmemory_enabled() &&
            !store.admit_collection_resize(object, 0,
                                           (created ? consumer_allocation_bytes(mine->first) : 0) +
                                               rows * pending_allocation_bytes()))
            throw Limit{};
    }

    GroupEdit(Shard& shard, KvObj* object, StreamGroup& group, Slice who, int64_t now)
        : store(shard.store()),
          object(object),
          live(group),
          cursor(group.last_delivered),
          entries_read(group.entries_read) {
        auto it = live.consumers.find(who.sv());
        created = it == live.consumers.end();
        if (created) {
            std::string identity(who.sv());
            growth = consumer_allocation_bytes(identity);
            if (!store.admit_collection_resize(object, 0, growth)) throw Limit{};
            it = fresh.try_emplace(std::move(identity)).first;
        }
        mine = &*it;
        consumer = {now, it->second.active_time};
    }

    // A repeated XCLAIM ID must see the earlier staged delivery.
    StreamPending* lookup(StreamID id) {
        auto it = changes.find(id);
        if (it != changes.end()) return it->second.consumer ? &it->second : nullptr;
        const auto old = live.pending.find(id);
        if (old == live.pending.end()) return nullptr;
        reserve(changes.size() + 1);
        return &changes.emplace(id, old->second).first->second;
    }

    void erase(StreamID id) {
        auto* row = lookup(id);
        if (!row) return;
        row->consumer = nullptr;
        released += pending_allocation_bytes();
    }

    StreamPending& deliver(StreamID id, int64_t now, uint64_t deliveries) {
        if (!changes.contains(id)) {
            reserve(changes.size() + 1);
            if (!live.pending.contains(id)) growth += pending_allocation_bytes();
        }
        return changes.insert_or_assign(id, StreamPending{mine, now, deliveries}).first->second;
    }

    // Nothing here allocates or can fail: map nodes change hands, and a row enters or leaves a
    // consumer's index by its links alone.
    void commit(StreamGroups& groups) {
        // A row that XCLAIM has only looked at is staged as it was, and when a consumer was last seen
        // is nothing that the log keeps.
        bool changed = created || id_compare(cursor, live.last_delivered) != 0 ||
                       entries_read != live.entries_read;
        ObjectSizeTracker tracker(store, object);
        if (created) live.consumers.insert(fresh.extract(fresh.begin()));
        mine->second.seen_time = consumer.seen_time;
        mine->second.active_time = consumer.active_time;
        while (!changes.empty()) {
            auto node = changes.extract(changes.begin());
            if (!node.mapped().consumer) {
                const auto old = live.pending.find(node.key());
                if (old == live.pending.end()) continue;
                old->second.consumer->second.pending.erase(&*old);
                live.pending.erase(old);
                changed = true;
                continue;
            }
            auto result = live.pending.insert(std::move(node));
            StreamPendingRow* row = &*result.position;
            if (result.inserted) {
                row->second.consumer->second.pending.insert(row);
                changed = true;
                continue;
            }
            // The row exists: it keeps its node and takes the staged holder, time and count.
            const StreamPending& staged = result.node.mapped();
            if (row->second.consumer != staged.consumer) {
                row->second.consumer->second.pending.erase(row);
                row->second.consumer = staged.consumer;
                staged.consumer->second.pending.insert(row);
                changed = true;
            }
            changed |= row->second.delivery_time != staged.delivery_time ||
                       row->second.delivery_count != staged.delivery_count;
            row->second.delivery_time = staged.delivery_time;
            row->second.delivery_count = staged.delivery_count;
        }
        live.last_delivered = cursor;
        live.entries_read = entries_read;
        groups.bytes_ += growth;
        groups.bytes_ -= released;
        if (changed) log_record_effect();
    }
};

// A logical progress counter is knowable only at the stream boundaries. Interior
// cursors after a deletion stay unknown until delivery reaches a known boundary.
// Use the existing persistent metadata, including the cached first live ID; never
// materialize the stream to compute a group's progress or lag.
bool tombstones_after(const StreamVal& value, const StreamID& cursor) {
    const StreamID deleted = value.header.max_deleted_entry_id;
    return value.entries() && (deleted.ms || deleted.seq) && id_compare(cursor, deleted) <= 0;
}

int64_t infer_entries_read(const StreamVal& value, const StreamID& delivered) {
    const StreamHeader& header = value.header;
    if (!header.entries_added) return 0;
    const int64_t added = std::bit_cast<int64_t>(header.entries_added);
    const uint64_t length = value.entries();
    const int last = id_compare(delivered, header.last_id);
    if (!length && last <= 0) return added;
    if ((delivered.ms || delivered.seq) && id_compare(delivered, header.max_deleted_entry_id) < 0)
        return -1;
    if (!last) return added;
    if (last > 0) return -1;
    if ((!header.max_deleted_entry_id.ms && !header.max_deleted_entry_id.seq) ||
        id_compare(header.max_deleted_entry_id, value.first_id) < 0) {
        const int first = id_compare(delivered, value.first_id);
        if (first <= 0 && length <= header.entries_added)
            return std::bit_cast<int64_t>(header.entries_added - length + (first == 0));
    }
    return -1;
}

bool group_lag(KvObj* object, const StreamHeader& header, const StreamGroup& group, int64_t& lag) {
    const StreamVal& value = *stream_value(object);  // groups always use external streams
    if (!header.entries_added || !value.entries()) {
        lag = 0;
        return true;
    }
    if (id_compare(group.last_delivered, value.first_id) < 0 &&
        id_compare(header.max_deleted_entry_id, value.first_id) < 0) {
        lag = static_cast<int64_t>(value.entries());
        return true;
    }
    const int64_t read = group.entries_read != -1 && !tombstones_after(value, group.last_delivered)
                             ? group.entries_read
                             : infer_entries_read(value, group.last_delivered);
    if (read == -1) return false;
    lag = std::bit_cast<int64_t>(header.entries_added - static_cast<uint64_t>(read));
    return true;
}

const char* const kXgroupHelp[] = {
    "XGROUP <subcommand> [<arg> [value] [opt] ...]. Subcommands are:",
    "CREATE <key> <groupname> <id|$> [option]",
    "    Create a new consumer group. Options are:",
    "    * MKSTREAM",
    "      Create the empty stream if it does not exist.",
    "    * ENTRIESREAD entries_read",
    "      Set the group's entries_read counter (internal use).",
    "CREATECONSUMER <key> <groupname> <consumer>",
    "    Create a new consumer in the specified group.",
    "DELCONSUMER <key> <groupname> <consumer>",
    "    Remove the specified consumer.",
    "DESTROY <key> <groupname>",
    "    Remove the specified group.",
    "SETID <key> <groupname> <id|$> [ENTRIESREAD entries_read]",
    "    Set the current group ID and entries_read counter.",
    "HELP",
    "    Print this help.",
};

const char* const kXinfoHelp[] = {
    "XINFO <subcommand> [<arg> [value] [opt] ...]. Subcommands are:",
    "CONSUMERS <key> <groupname>",
    "    Show consumers of <groupname>.",
    "GROUPS <key>",
    "    Show the stream consumer groups.",
    "STREAM <key> [FULL [COUNT <count>]",
    "    Show information about the stream.",
    "HELP",
    "    Print this help.",
};

void reply_help(Op& op, const char* const* lines, size_t count) {
    reply_array_header(op.sink(), count);
    for (size_t i = 0; i < count; i++) reply_simple(op.sink(), lines[i]);
}

void reply_stream_subcommand_syntax(Op& op) {
    command_reply_subcommand_error(op, op.spec->name, false);
}

template <bool kNotify>
void cmd_xgroup(Shard& shard, Op& op) {
    int16_t first_key = 0;
    if (!command_validate_container_subcommand(op, *op.spec, first_key)) return;
    const Slice sub = op.arg(1);
    if (sub.eq_icase("help")) {
        reply_help(op, kXgroupHelp, sizeof(kXgroupHelp) / sizeof(kXgroupHelp[0]));
        return;
    }
    const bool create = sub.eq_icase("create");
    const bool setid = sub.eq_icase("setid");
    bool mkstream = false;
    int64_t entries_read = -1;
    // Redis parses the optional tail before the key/group lookup and the ID.
    for (uint32_t pos = 5; pos < op.argc();) {
        if (create && op.arg(pos).eq_icase("mkstream")) {
            mkstream = true;
            pos++;
            continue;
        }
        if ((create || setid) && op.arg(pos).eq_icase("entriesread") && pos + 1 < op.argc()) {
            if (!parse_i64_option(op.arg(pos + 1), entries_read)) {
                reply_err(op.sink(), "ERR value is not an integer or out of range");
                return;
            }
            if (entries_read < -1) {
                reply_err(op.sink(), "ERR value for ENTRIESREAD must be positive or -1");
                return;
            }
            pos += 2;
            continue;
        }
        reply_stream_subcommand_syntax(op);
        return;
    }
    const Slice key = op.arg(2);
    // A committed DEL may already have been materialized by owner cleanup,
    // leaving no atomic record for the dispatch publication hook to observe.
    // Publish the old group state before CREATE can replace it. EXEC/plain
    // views retain their existing deferred publication; no object is borrowed
    // across this call because waking a group reader can replace the stream.
    if (create && shard.has_blocking_waiters())
        blocking_publish_key(shard, op.hash, key.p, key.n, key.ns);
    KvObj* object = shard.store_find<kNotify>(op.hash, key);
    if (object && !obj_type_check(object, Type::Stream, op.sink())) return;
    if (!object && !mkstream) {
        reply_err(
            op.sink(),
            "ERR The XGROUP subcommand requires the key to exist. Note that for CREATE you may want to use the MKSTREAM option to create an empty stream automatically.");
        return;
    }

    if (create) {
        if (op.argc() > 8) {
            reply_stream_subcommand_syntax(op);
            return;
        }
        StreamID id{};
        const bool latest = op.arg(4).n == 1 && op.arg(4).p[0] == '$';
        if (!latest && !stream_parse_id(op.arg(4), id)) {
            invalid_id(op);
            return;
        }
        if (object && find_group(object, op.arg(3))) {
            reply_err(op.sink(), "BUSYGROUP Consumer Group name already exists");
            return;
        }
        if (!object) {
            if (!stream_create_empty_external(shard, op, kNotify, object)) return;
            watch_record_modified(shard, key);
        }
        if (!stream_force_external(shard, op, object, kNotify)) return;
        StreamHeader header;
        if (!stream_object_header(object, header)) {
            reply_err(op.sink(), "ERR corrupt stream encoding");
            return;
        }
        if (latest) id = header.last_id;
        ObjectSizeTracker tracker(shard.store(), object);
        StreamGroups* groups = nullptr;
        StreamVal* value = stream_value(object);
        if (!value || !ensure_group_container(*value, groups)) {
            reply_err(op.sink(), "ERR out of memory");
            return;
        }
        try {
            StreamGroup group;
            group.last_delivered = id;
            group.entries_read = entries_read;
            const auto [it, inserted] =
                groups->groups.emplace(std::string(op.arg(3).p, op.arg(3).n), std::move(group));
            if (!inserted) {
                reply_err(op.sink(), "BUSYGROUP Consumer Group name already exists");
                return;
            }
            groups->note_insert(group_allocation_bytes(it->first, it->second));
        } catch (const std::bad_alloc&) {
            maybe_release_groups(*value);
            reply_err(op.sink(), "ERR out of memory");
            return;
        }
        if constexpr (kNotify)
            notify_record(shard, op, NOTIFY_STREAM, NotifyEventId::XgroupCreate, key);
        reply_ok(op.sink());
        return;
    }

    if (op.argc() < 4) {
        reply_syntax(op.sink());
        return;
    }
    StreamGroup* group = find_group(object, op.arg(3));

    if (sub.eq_icase("destroy")) {
        if (op.argc() != 4) {
            reply_syntax(op.sink());
            return;
        }
        StreamGroups* groups = groups_of(object);
        if (!groups || !group) {
            reply_int(op.sink(), 0);
            return;
        }
        ObjectSizeTracker tracker(shard.store(), object);
        const auto found = groups->groups.find(std::string_view(op.arg(3).p, op.arg(3).n));
        groups->note_delete(group_allocation_bytes(found->first, found->second));
        groups->groups.erase(found);
        maybe_release_groups(*stream_value(object));
        if constexpr (kNotify)
            notify_record(shard, op, NOTIFY_STREAM, NotifyEventId::XgroupDestroy, key);
        reply_int(op.sink(), 1);
        if (shard.has_blocking_waiters())
            blocking_publish_key(shard, FlatStore::hash_key(key), key.p, key.n, key.ns);
        return;
    }
    if (!group) {
        reply_nogroup_subcommand(op, key, op.arg(3));
        return;
    }

    if (sub.eq_icase("createconsumer")) {
        if (op.argc() != 5) {
            reply_syntax(op.sink());
            return;
        }
        bool created;
        try {
            GroupEdit edit(shard, object, *group, op.arg(4), shard.now_ms());
            created = edit.created;
            if (created) edit.commit(*groups_of(object));
        } catch (const GroupEdit::Limit&) {
            reply_maxmemory_oom(op);
            return;
        } catch (const std::bad_alloc&) {
            reply_err(op.sink(), "ERR out of memory");
            return;
        }
        if constexpr (kNotify)
            if (created)
                notify_record(shard, op, NOTIFY_STREAM, NotifyEventId::XgroupCreateconsumer, key);
        reply_int(op.sink(), created ? 1 : 0);
        return;
    }
    if (sub.eq_icase("delconsumer")) {
        if (op.argc() != 5) {
            reply_syntax(op.sink());
            return;
        }
        auto consumer = group->consumers.find(op.arg(4).sv());
        if (consumer == group->consumers.end()) {
            reply_int(op.sink(), 0);
            return;
        }
        ObjectSizeTracker tracker(shard.store(), object);
        StreamGroups* groups = groups_of(object);
        // Its own rows only, each found again in the group's map by its ID.
        const uint64_t removed = consumer->second.pending.size();
        for (StreamPendingRow* row = consumer->second.pending.first(); row;) {
            StreamPendingRow* const following = ConsumerPending::next(row);
            erase_pending(*groups, *group, group->pending.find(row->first));
            row = following;
        }
        groups->note_delete(consumer_allocation_bytes(consumer->first));
        group->consumers.erase(consumer);
        if constexpr (kNotify)
            notify_record(shard, op, NOTIFY_STREAM, NotifyEventId::XgroupDelconsumer, key);
        reply_int(op.sink(), static_cast<long long>(removed));
        return;
    }
    if (setid) {
        if (op.argc() != 5 && op.argc() != 7) {
            reply_stream_subcommand_syntax(op);
            return;
        }
        StreamHeader header;
        if (!stream_object_header(object, header)) {
            reply_err(op.sink(), "ERR corrupt stream encoding");
            return;
        }
        StreamID id{};
        if (op.arg(4).n == 1 && op.arg(4).p[0] == '$')
            id = header.last_id;
        else if (!stream_parse_id(op.arg(4), id, 0, true)) {
            invalid_id(op);
            return;
        }
        ObjectSizeTracker tracker(shard.store(), object);
        group->last_delivered = id;
        group->entries_read = entries_read;
        if constexpr (kNotify)
            notify_record(shard, op, NOTIFY_STREAM, NotifyEventId::XgroupSetid, key);
        reply_ok(op.sink());
        return;
    }

    reply_err(op.sink(),
              "ERR unknown subcommand or wrong number of arguments for 'XGROUP'. Try XGROUP HELP.");
}

template <bool kNotify>
void cmd_xreadgroup(Shard& shard, Op& op) {
    (void)kNotify;
    // BLOCK is interpreted by blocking dispatch. A direct invocation (including
    // an EXEC child) must complete now, while retaining full argument validation.
    (void)stream_xreadgroup_execute(shard, op, false);
}

template <bool kNotify>
void cmd_xack(Shard& shard, Op& op) {
    // The key and the group come first, as in Redis: without one of them the answer is 0, and
    // the IDs are not looked at. With both, one bad ID refuses the whole command.
    KvObj* object = shard.store_find_read<kNotify>(op.hash, op.arg(1));
    if (!object) {
        reply_int(op.sink(), 0);
        return;
    }
    if (!obj_type_check(object, Type::Stream, op.sink())) return;
    StreamGroups* groups = groups_of(object);
    StreamGroup* group = find_group(object, op.arg(2));
    if (!group) {
        reply_int(op.sink(), 0);
        return;
    }
    std::vector<StreamID> ids;
    try {
        ids.resize(op.argc() - 3);
    } catch (const std::bad_alloc&) {
        reply_err(op.sink(), "ERR out of memory");
        return;
    }
    for (uint32_t i = 3; i < op.argc(); i++)
        if (!stream_parse_id(op.arg(i), ids[i - 3])) {
            invalid_id(op);
            return;
        }
    ObjectSizeTracker tracker(shard.store(), object);
    uint64_t removed = 0;
    for (const StreamID& id : ids) {
        const auto pending = group->pending.find(id);
        if (pending == group->pending.end()) continue;
        erase_pending(*groups, *group, pending);
        removed++;
    }
    if (removed) log_record_effect();
    reply_int(op.sink(), static_cast<long long>(removed));
}

template <bool kNotify>
void cmd_xpending(Shard& shard, Op& op) {
    // All arguments first, as in Redis, then the key and the group.
    int64_t min_idle = 0, count = 0;
    StreamID start{}, end{};
    uint32_t consumer_arg = 0;
    if (op.argc() != 3) {
        uint32_t pos = 3;
        if (op.argc() < 6 || op.argc() > 9) {
            reply_syntax(op.sink());
            return;
        }
        if (op.arg(pos).eq_icase("idle")) {
            if (!parse_i64_option(op.arg(4), min_idle)) {
                reply_err(op.sink(), "ERR value is not an integer or out of range");
                return;
            }
            if (op.argc() < 8) {
                reply_syntax(op.sink());
                return;
            }
            pos = 5;
        }
        if (!parse_i64_option(op.arg(pos + 2), count)) {
            reply_err(op.sink(), "ERR value is not an integer or out of range");
            return;
        }
        if (!stream_parse_range_start(op, op.arg(pos), start) ||
            !stream_parse_range_end(op, op.arg(pos + 1), end))
            return;
        if (pos + 3 < op.argc()) consumer_arg = pos + 3;
    }
    KvObj* object = shard.store_find_read<kNotify>(op.hash, op.arg(1));
    if (!object) {
        reply_nogroup(op, op.arg(1), op.arg(2));
        return;
    }
    if (!obj_type_check(object, Type::Stream, op.sink())) return;
    StreamGroup* group = find_group(object, op.arg(2));
    if (!group) {
        reply_nogroup(op, op.arg(1), op.arg(2));
        return;
    }
    if (op.argc() == 3) {
        reply_array_header(op.sink(), 4);
        reply_int(op.sink(), static_cast<long long>(group->pending.size()));
        if (group->pending.empty()) {
            reply_null(op.sink(), op.resp3());
            reply_null(op.sink(), op.resp3());
            reply_null_array(op.sink(), op.resp3());
            return;
        }
        reply_id(op, group->pending.begin()->first);
        reply_id(op, group->pending.rbegin()->first);
        // The consumers that hold something, by name, each with its own count.
        uint64_t holders = 0;
        for (const auto& [name, consumer] : group->consumers) {
            (void)name;
            holders += consumer.pending.size() != 0;
        }
        reply_array_header(op.sink(), holders);
        for (const auto& [name, consumer] : group->consumers) {
            if (!consumer.pending.size()) continue;
            reply_array_header(op.sink(), 2);
            reply_bulk(op.sink(), Slice(name.data(), name.size()));
            char number[24];
            const uint32_t n = u64_to_dec(number, consumer.pending.size());
            reply_bulk(op.sink(), Slice(number, n));
        }
        return;
    }

    const int64_t now = shard.now_ms();
    std::vector<std::pair<StreamID, const StreamPending*>> matches;
    // False past the end of the range; a row that has not been idle long enough is passed over.
    const auto take = [&](const StreamPendingRow& row) {
        if (id_compare(row.first, end) > 0) return false;
        const int64_t idle = std::max<int64_t>(now - row.second.delivery_time, 0);
        if (idle >= min_idle) matches.emplace_back(row.first, &row.second);
        return true;
    };
    const auto room = [&] { return matches.size() < static_cast<uint64_t>(count); };
    try {
        if (count > 0 && !consumer_arg) {
            for (auto it = group->pending.lower_bound(start);
                 it != group->pending.end() && room() && take(*it); ++it) {
            }
        } else if (count > 0) {
            // A named consumer answers from its own rows; an unknown name holds none.
            const auto who = group->consumers.find(op.arg(consumer_arg).sv());
            for (StreamPendingRow* row =
                     who == group->consumers.end() ? nullptr : who->second.pending.from(start);
                 row && room() && take(*row); row = ConsumerPending::next(row)) {
            }
        }
    } catch (const std::bad_alloc&) {
        reply_err(op.sink(), "ERR out of memory");
        return;
    }
    reply_array_header(op.sink(), matches.size());
    for (const auto& [id, pending] : matches) {
        reply_array_header(op.sink(), 4);
        reply_id(op, id);
        const std::string& holder = pending->consumer->first;
        reply_bulk(op.sink(), Slice(holder.data(), holder.size()));
        reply_int(op.sink(), now > pending->delivery_time ? now - pending->delivery_time : 0);
        reply_int(op.sink(), static_cast<long long>(pending->delivery_count));
    }
}

bool own_borrowed_entry(const StreamBorrowedEntry& source, StreamOwnedEntry& destination) {
    try {
        destination = StreamOwnedEntry{};
        destination.id = source.id;
        destination.deleted = source.deleted;
        destination.fields.reserve(source.fields->size());
        destination.values.reserve(source.values->size());
        for (Slice field : *source.fields) destination.fields.emplace_back(field.p, field.n);
        for (Slice value : *source.values) destination.values.emplace_back(value.p, value.n);
    } catch (const std::bad_alloc&) {
        return false;
    }
    return true;
}

template <bool kNotify>
void cmd_xclaim(Shard& shard, Op& op) try {
    // The order of Redis: the key and the group, the least idle time, the IDs up to the first
    // argument that is none (there can be none at all: the consumer is seen all the same), then
    // the options, of which a later one replaces an earlier one.
    KvObj* object = shard.store_find_read<kNotify>(op.hash, op.arg(1));
    if (object && !obj_type_check(object, Type::Stream, op.sink())) return;
    StreamGroup* group = find_group(object, op.arg(2));
    if (!group) {
        reply_nogroup(op, op.arg(1), op.arg(2));
        return;
    }
    StreamGroups* groups = groups_of(object);
    int64_t min_idle = 0;
    if (!parse_i64_option(op.arg(4), min_idle)) {
        reply_err(op.sink(), "ERR Invalid min-idle-time argument for XCLAIM");
        return;
    }
    std::vector<StreamID> ids;
    uint32_t pos = 5;
    for (StreamID id; pos < op.argc() && stream_parse_id(op.arg(pos), id); ++pos) ids.push_back(id);
    const int64_t now = shard.now_ms();
    // A delivery time from IDLE or TIME that is not between 0 and now means now, and a negative
    // count means that none was given: clients compute both, with clocks of their own.
    int64_t delivered = now, retry = -1;
    StreamID last_id{};
    bool force = false, justid = false;
    for (; pos < op.argc(); ++pos) {
        const Slice option = op.arg(pos);
        const bool more = pos + 1 < op.argc();
        const char* const number = !more                           ? nullptr
                                   : option.eq_icase("idle")       ? "IDLE"
                                   : option.eq_icase("time")       ? "TIME"
                                   : option.eq_icase("retrycount") ? "RETRYCOUNT"
                                                                   : nullptr;
        if (option.eq_icase("force")) {
            force = true;
        } else if (option.eq_icase("justid")) {
            justid = true;
        } else if (number) {
            int64_t value = 0;
            if (!parse_i64_option(op.arg(++pos), value)) {
                const std::string error =
                    std::string("ERR Invalid ") + number + " option argument for XCLAIM";
                reply_err(op.sink(), error.data(), error.size());
                return;
            }
            if (*number == 'R')
                retry = value;
            else
                delivered = *number == 'T' ? value
                                           : static_cast<int64_t>(static_cast<uint64_t>(now) -
                                                                  static_cast<uint64_t>(value));
        } else if (more && option.eq_icase("lastid")) {
            if (!stream_parse_id(op.arg(++pos), last_id)) {
                invalid_id(op);
                return;
            }
        } else {
            std::string error = "ERR Unrecognized XCLAIM option '";
            error.append(option.p, option.n);
            error += "'";
            reply_err(op.sink(), error.data(), error.size());
            return;
        }
    }
    if (delivered < 0 || delivered > now) delivered = now;

    GroupEdit edit(shard, object, *group, op.arg(3), now);
    std::vector<StreamOwnedEntry> claimed;
    try {
        claimed.reserve(ids.size());
    } catch (const std::bad_alloc&) {
        reply_err(op.sink(), "ERR out of memory");
        return;
    }
    for (const StreamID& id : ids) {
        auto* pending = edit.lookup(id);
        StreamOwnedEntry entry;
        bool found = false;
        if (!stream_object_find(object, id, entry, found)) {
            reply_err(op.sink(), "ERR out of memory");
            return;
        }
        if (!found || entry.deleted) {
            if (pending) edit.erase(id);
            continue;
        }
        if (!pending) {
            if (!force) continue;
            pending = &edit.deliver(id, now,
                                    retry >= 0 ? static_cast<uint64_t>(retry)
                                    : justid   ? 1
                                               : 2);
        } else {
            if (std::max<int64_t>(now - pending->delivery_time, 0) < min_idle) continue;
            pending->consumer = edit.mine;
            if (retry >= 0)
                pending->delivery_count = static_cast<uint64_t>(retry);
            else if (!justid)
                pending->delivery_count++;
        }
        pending->delivery_time = delivered;
        edit.consumer.active_time = now;
        claimed.push_back(std::move(entry));
    }
    if (id_compare(last_id, edit.cursor) > 0) edit.cursor = last_id;
    edit.commit(*groups);
    if constexpr (kNotify)
        if (edit.created) notify_implicit_consumer(shard, &op, op.arg(1));
    reply_array_header(op.sink(), claimed.size());
    for (const StreamOwnedEntry& entry : claimed) {
        if (justid)
            reply_id(op, entry.id);
        else
            reply_entry(op, entry, false);
    }
} catch (const GroupEdit::Limit&) {
    reply_maxmemory_oom(op);
} catch (const std::bad_alloc&) {
    reply_err(op.sink(), "ERR out of memory");
}

template <bool kNotify>
void cmd_xautoclaim(Shard& shard, Op& op) try {
    uint64_t min_idle = 0;
    StreamID start{};
    {
        // Redis takes min-idle-time as a signed canonical integer and clamps a negative one to 0,
        // so "XAUTOCLAIM key g c -1 0" reaches the group lookup while "... 05 0" does not.
        int64_t parsed = 0;
        if (!parse_i64_option(op.arg(4), parsed)) {
            reply_err(op.sink(), "ERR Invalid min-idle-time argument for XAUTOCLAIM");
            return;
        }
        min_idle = parsed < 0 ? 0 : static_cast<uint64_t>(parsed);
    }
    if (!stream_parse_range_start(op, op.arg(5), start)) return;
    uint64_t count = 100;
    bool justid = false;
    for (uint32_t pos = 6; pos < op.argc();) {
        if (op.arg(pos).eq_icase("count") && pos + 1 < op.argc()) {
            int64_t parsed = 0;
            if (!parse_i64_option(op.arg(pos + 1), parsed) || parsed < 1 ||
                static_cast<uint64_t>(parsed) > uint64_t{INT64_MAX} / sizeof(StreamID)) {
                reply_err(op.sink(), "ERR COUNT must be > 0");
                return;
            }
            count = static_cast<uint64_t>(parsed);
            pos += 2;
        } else if (op.arg(pos).eq_icase("justid") && !justid) {
            justid = true;
            pos++;
        } else {
            reply_syntax(op.sink());
            return;
        }
    }
    KvObj* object = shard.store_find_read<kNotify>(op.hash, op.arg(1));
    if (!object) {
        reply_nogroup(op, op.arg(1), op.arg(2));
        return;
    }
    if (!obj_type_check(object, Type::Stream, op.sink())) return;
    StreamGroups* groups = groups_of(object);
    StreamGroup* group = find_group(object, op.arg(2));
    if (!group) {
        reply_nogroup(op, op.arg(1), op.arg(2));
        return;
    }
    std::vector<StreamID> deleted;
    // Redis reserves COUNT IDs before creating/touching the consumer. A syntactically valid
    // but unallocatable count has its own error and must leave group metadata unchanged.
    try {
        deleted.reserve(count);
    } catch (const std::bad_alloc&) {
        reply_err(op.sink(),
                  "ERR Insufficient memory, failed allocating transient memory, COUNT too high.");
        return;
    }
    const int64_t now = shard.now_ms();
    GroupEdit edit(shard, object, *group, op.arg(3), now);
    std::vector<StreamOwnedEntry> claimed;
    const size_t capacity = std::min<uint64_t>(count, group->pending.size());
    try {
        claimed.reserve(capacity);
    } catch (const std::bad_alloc&) {
        reply_err(op.sink(), "ERR out of memory");
        return;
    }
    const uint64_t max_scan = count > UINT64_MAX / 10 ? UINT64_MAX : count * 10;
    struct AutoClaimScan {
        GroupEdit& edit;
        PendingMap::iterator pending;
        int64_t now;
        uint64_t min_idle;
        uint64_t count;
        uint64_t max_scan;
        uint64_t scanned = 0;
        bool justid;
        bool copy_failed = false;
        std::vector<StreamOwnedEntry>* claimed;
        std::vector<StreamID>* deleted;
    } scan{edit,    group->pending.lower_bound(start),
           now,     min_idle,
           count,   max_scan,
           0,       justid,
           false,   &claimed,
           &deleted};
    const auto next_pending = [](void* context, StreamID& target) {
        auto& scan = *static_cast<AutoClaimScan*>(context);
        if (scan.copy_failed || scan.pending == scan.edit.live.pending.end() ||
            scan.scanned >= scan.max_scan ||
            scan.claimed->size() + scan.deleted->size() >= scan.count)
            return false;
        target = scan.pending->first;
        return true;
    };
    const auto visit_pending = [](void* context, const StreamID& target,
                                  const StreamBorrowedEntry* source) {
        auto& scan = *static_cast<AutoClaimScan*>(context);
        auto current = scan.pending++;
        scan.scanned++;
        if (!source || source->deleted) {
            scan.deleted->push_back(target);
            scan.edit.erase(target);
            return;
        }
        const uint64_t idle = scan.now > current->second.delivery_time
                                  ? static_cast<uint64_t>(scan.now - current->second.delivery_time)
                                  : 0;
        if (idle < scan.min_idle) return;
        StreamOwnedEntry entry;
        if (scan.justid)
            entry.id = target;
        else if (!own_borrowed_entry(*source, entry)) {
            scan.copy_failed = true;
            return;
        }
        scan.edit.deliver(target, scan.now, current->second.delivery_count + !scan.justid);
        scan.edit.consumer.active_time = scan.now;
        scan.claimed->push_back(std::move(entry));
    };
    if (!stream_object_merge_scan(object, &scan, next_pending, visit_pending) || scan.copy_failed) {
        reply_err(op.sink(), "ERR out of memory");
        return;
    }
    const StreamID cursor = scan.pending == group->pending.end() ? StreamID{} : scan.pending->first;
    edit.commit(*groups);
    if constexpr (kNotify)
        if (edit.created) notify_implicit_consumer(shard, &op, op.arg(1));
    reply_array_header(op.sink(), 3);
    reply_id(op, cursor);
    reply_array_header(op.sink(), claimed.size());
    for (const StreamOwnedEntry& entry : claimed) {
        if (justid)
            reply_id(op, entry.id);
        else
            reply_entry(op, entry, false);
    }
    reply_array_header(op.sink(), deleted.size());
    for (const StreamID& id : deleted) reply_id(op, id);
} catch (const GroupEdit::Limit&) {
    reply_maxmemory_oom(op);
} catch (const std::bad_alloc&) {
    reply_err(op.sink(), "ERR out of memory");
}

template <bool kNotify>
void cmd_xsetid(Shard& shard, Op& op) {
    StreamID id{};
    if (!stream_parse_id(op.arg(2), id)) {
        invalid_id(op);
        return;
    }
    bool entries_set = false;
    uint64_t entries_added = 0;
    StreamID max_deleted{};
    for (uint32_t pos = 3; pos < op.argc();) {
        if (op.arg(pos).eq_icase("entriesadded") && pos + 1 < op.argc()) {
            int64_t parsed = 0;
            if (!parse_i64_option(op.arg(pos + 1), parsed)) {
                reply_err(op.sink(), "ERR value is not an integer or out of range");
                return;
            }
            if (parsed < 0) {
                reply_err(op.sink(), "ERR entries_added must be positive");
                return;
            }
            entries_added = static_cast<uint64_t>(parsed);
            entries_set = true;
            pos += 2;
        } else if (op.arg(pos).eq_icase("maxdeletedid") && pos + 1 < op.argc()) {
            if (!stream_parse_id(op.arg(pos + 1), max_deleted)) {
                invalid_id(op);
                return;
            }
            if (id_compare(id, max_deleted) < 0) {
                reply_err(
                    op.sink(),
                    "ERR The ID specified in XSETID is smaller than the provided max_deleted_entry_id");
                return;
            }
            pos += 2;
        } else {
            reply_syntax(op.sink());
            return;
        }
    }
    KvObj* object = shard.store_find<kNotify>(op.hash, op.arg(1));
    if (!object) {
        reply_err(op.sink(), "ERR no such key");
        return;
    }
    if (!obj_type_check(object, Type::Stream, op.sink())) return;
    StreamHeader header;
    if (!stream_object_header(object, header)) {
        reply_err(op.sink(), "ERR corrupt stream encoding");
        return;
    }
    // A supplied watermark cannot hide the current one: deleted entries can
    // still be pending in a group, so rewinding through them would reuse an ID.
    if (id_compare(id, header.max_deleted_entry_id) < 0) {
        reply_err(op.sink(),
                  "ERR The ID specified in XSETID is smaller than current max_deleted_entry_id");
        return;
    }
    const uint64_t length = stream_object_live_length(object);
    if (length) {
        StreamID top{};
        if (!stream_object_last_live(object, top)) {
            reply_err(op.sink(), "ERR corrupt stream encoding");
            return;
        }
        if (id_compare(id, top) < 0) {
            reply_err(op.sink(),
                      "ERR The ID specified in XSETID is smaller than the target stream top item");
            return;
        }
        if (entries_set && entries_added < length) {
            reply_err(
                op.sink(),
                "ERR The entries_added specified in XSETID is smaller than the target stream length");
            return;
        }
    }
    ObjectSizeTracker tracker(shard.store(), object);
    header.last_id = id;
    if (entries_set) header.entries_added = entries_added;
    if (max_deleted.ms || max_deleted.seq) header.max_deleted_entry_id = max_deleted;
    if (!stream_object_update_header(object, header)) {
        reply_err(op.sink(), "ERR corrupt stream encoding");
        return;
    }
    if constexpr (kNotify)
        notify_record(shard, op, NOTIFY_STREAM, NotifyEventId::Xsetid, op.arg(1));
    reply_ok(op.sink());
}

void reply_info_header(Op& op, uint32_t pairs) {
    if (op.resp3())
        reply_map_header(op.sink(), pairs, true);
    else
        reply_array_header(op.sink(), pairs * 2);
}

void reply_name(Op& op, const char* name) {
    reply_bulk(op.sink(), Slice(name, static_cast<uint32_t>(std::strlen(name))));
}

void reply_nullable_i64(Op& op, int64_t value) {
    if (value == -1)
        reply_null(op.sink(), op.resp3());
    else
        reply_int(op.sink(), value);
}

uint8_t stream_index_byte(const StreamID& id, unsigned depth) {
    const uint64_t word = depth < 8 ? id.ms : id.seq;
    return static_cast<uint8_t>(word >> (8 * (7 - (depth & 7))));
}

// The physical node index is sorted, rather than allocated as a radix tree.
// Expose Redis's radix topology of these ACTUAL macro-node base IDs: each
// compressed run, branch and terminal counts once, including the empty root.
// Big-endian 128-bit IDs have fixed length, so recursion is bounded by 16 and
// needs no allocation or maintained counters on XADD's operation path.
uint64_t stream_index_nodes(const StreamIndex& index, size_t begin, size_t end,
                            unsigned depth = 0) {
    if (begin == end || depth == 16) return 1;
    if (end - begin == 1) return 2;  // remaining compressed run and terminal
    unsigned shared = depth;
    while (shared < 16 && stream_index_byte(index[begin].base_id, shared) ==
                              stream_index_byte(index[end - 1].base_id, shared))
        ++shared;
    if (shared != depth) return 1 + stream_index_nodes(index, begin, end, shared);
    uint64_t nodes = 1;  // branch edges consume one byte before each child
    for (size_t first = begin; first < end;) {
        size_t last = first + 1;
        while (last < end && stream_index_byte(index[first].base_id, depth) ==
                                 stream_index_byte(index[last].base_id, depth))
            ++last;
        nodes += stream_index_nodes(index, first, last, depth + 1);
        first = last;
    }
    return nodes;
}

void reply_group_info(Op& op, KvObj* object, const StreamHeader& header, const std::string& name,
                      const StreamGroup& group, bool full, uint64_t count) {
    int64_t lag = 0;
    const bool has_lag = group_lag(object, header, group, lag);
    reply_info_header(op, full ? 7 : 6);
    reply_name(op, "name");
    reply_bulk(op.sink(), Slice(name.data(), name.size()));
    if (!full) {
        reply_name(op, "consumers");
        reply_int(op.sink(), group.consumers.size());
        reply_name(op, "pending");
        reply_int(op.sink(), group.pending.size());
    }
    reply_name(op, "last-delivered-id");
    reply_id(op, group.last_delivered);
    reply_name(op, "entries-read");
    reply_nullable_i64(op, group.entries_read);
    reply_name(op, "lag");
    if (has_lag)
        reply_int(op.sink(), lag);
    else
        reply_null(op.sink(), op.resp3());
    if (!full) return;
    reply_name(op, "pel-count");
    reply_int(op.sink(), group.pending.size());
    reply_name(op, "pending");
    reply_array_header(op.sink(), std::min<uint64_t>(count, group.pending.size()));
    uint64_t emitted = 0;
    for (const auto& [id, pending] : group.pending) {
        if (emitted++ >= count) break;
        reply_array_header(op.sink(), 4);
        reply_id(op, id);
        const std::string& holder = pending.consumer->first;
        reply_bulk(op.sink(), Slice(holder.data(), holder.size()));
        reply_int(op.sink(), pending.delivery_time);
        reply_int(op.sink(), pending.delivery_count);
    }
    reply_name(op, "consumers");
    reply_array_header(op.sink(), group.consumers.size());
    for (const auto& [consumer_name, consumer] : group.consumers) {
        reply_info_header(op, 5);
        reply_name(op, "name");
        reply_bulk(op.sink(), Slice(consumer_name.data(), consumer_name.size()));
        reply_name(op, "seen-time");
        reply_int(op.sink(), consumer.seen_time);
        reply_name(op, "active-time");
        reply_int(op.sink(), consumer.active_time);
        const uint64_t pel_count = consumer.pending.size();
        reply_name(op, "pel-count");
        reply_int(op.sink(), pel_count);
        reply_name(op, "pending");
        reply_array_header(op.sink(), std::min<uint64_t>(count, pel_count));
        uint64_t consumer_emitted = 0;
        for (StreamPendingRow* row = consumer.pending.first(); row && consumer_emitted < count;
             row = ConsumerPending::next(row), ++consumer_emitted) {
            reply_array_header(op.sink(), 3);
            reply_id(op, row->first);
            reply_int(op.sink(), row->second.delivery_time);
            reply_int(op.sink(), row->second.delivery_count);
        }
    }
}

template <bool kNotify>
void cmd_xinfo(Shard& shard, Op& op) {
    int16_t first_key = 0;
    if (!command_validate_container_subcommand(op, *op.spec, first_key)) return;
    const Slice sub = op.arg(1);
    if (sub.eq_icase("help")) {
        reply_help(op, kXinfoHelp, sizeof(kXinfoHelp) / sizeof(kXinfoHelp[0]));
        return;
    }
    KvObj* object = shard.store_find_read<kNotify>(op.hash, op.arg(2));
    if (!object) {
        reply_err(op.sink(), "ERR no such key");
        return;
    }
    if (!obj_type_check(object, Type::Stream, op.sink())) return;
    StreamHeader header;
    if (!stream_object_header(object, header)) {
        reply_err(op.sink(), "ERR corrupt stream encoding");
        return;
    }
    const StreamGroups* groups = groups_of(object);
    if (sub.eq_icase("groups")) {
        if (op.argc() != 3) {
            reply_syntax(op.sink());
            return;
        }
        reply_array_header(op.sink(), groups ? groups->groups.size() : 0);
        if (groups)
            for (const auto& [name, group] : groups->groups)
                reply_group_info(op, object, header, name, group, false, 0);
        return;
    }
    if (sub.eq_icase("consumers")) {
        if (op.argc() != 4) {
            reply_syntax(op.sink());
            return;
        }
        const StreamGroup* group = find_group(object, op.arg(3));
        if (!group) {
            reply_nogroup_subcommand(op, op.arg(2), op.arg(3));
            return;
        }
        reply_array_header(op.sink(), group->consumers.size());
        const int64_t now = shard.now_ms();
        for (const auto& [name, consumer] : group->consumers) {
            reply_info_header(op, 4);
            reply_name(op, "name");
            reply_bulk(op.sink(), Slice(name.data(), name.size()));
            reply_name(op, "pending");
            reply_int(op.sink(), consumer.pending.size());
            reply_name(op, "idle");
            reply_int(op.sink(), consumer.seen_time < 0 || now < consumer.seen_time
                                     ? 0
                                     : now - consumer.seen_time);
            reply_name(op, "inactive");
            reply_int(op.sink(),
                      consumer.active_time < 0
                          ? -1
                          : (now < consumer.active_time ? 0 : now - consumer.active_time));
        }
        return;
    }
    if (!sub.eq_icase("stream")) {
        reply_err(
            op.sink(),
            "ERR unknown subcommand or wrong number of arguments for 'XINFO'. Try XINFO HELP.");
        return;
    }
    bool full = false;
    uint64_t count = 10;
    if (op.argc() > 3) {
        if (!op.arg(3).eq_icase("full")) {
            reply_stream_subcommand_syntax(op);
            return;
        }
        full = true;
        if (op.argc() == 6) {
            if (!op.arg(4).eq_icase("count")) {
                reply_stream_subcommand_syntax(op);
                return;
            }
            int64_t parsed = 0;
            if (!parse_i64_option(op.arg(5), parsed)) {
                reply_err(op.sink(), "ERR value is not an integer or out of range");
                return;
            }
            count = parsed < 0 ? 10 : static_cast<uint64_t>(parsed);
            if (count == 0) count = UINT64_MAX;
        } else if (op.argc() != 4) {
            reply_stream_subcommand_syntax(op);
            return;
        }
    }
    const uint64_t length = stream_object_live_length(object);
    CollectionRef stream(object);
    const StreamVal* external = stream.encoding() == CollectionEncoding::Compact
                                    ? nullptr
                                    : stream.external_as<StreamVal>();
    const uint64_t tree_keys = external ? external->index.size() : (stream.compact().size() > 1);
    const uint64_t tree_nodes = external
                                    ? stream_index_nodes(external->index, 0, external->index.size())
                                    : (tree_keys ? 2 : 1);
    StreamID first{}, last{};
    if (!stream_object_first_live(object, first) || !stream_object_last_live(object, last)) {
        reply_err(op.sink(), "ERR corrupt stream encoding");
        return;
    }
    std::vector<StreamOwnedEntry> first_entry, last_entry;
    if (length) {
        if (!stream_object_collect(object, first, false, 1, false, first_entry)) {
            reply_err(op.sink(), "ERR corrupt stream encoding");
            return;
        }
        StreamOwnedEntry found;
        bool present = false;
        if (!stream_object_find(object, last, found, present)) {
            reply_err(op.sink(), "ERR corrupt stream encoding");
            return;
        }
        if (present) {
            last_entry.clear();
            last_entry.push_back(std::move(found));
        }
    }
    if (!full) {
        reply_info_header(op, 10);
        reply_name(op, "length");
        reply_int(op.sink(), length);
        reply_name(op, "radix-tree-keys");
        reply_int(op.sink(), tree_keys);
        reply_name(op, "radix-tree-nodes");
        reply_int(op.sink(), tree_nodes);
        reply_name(op, "last-generated-id");
        reply_id(op, header.last_id);
        reply_name(op, "max-deleted-entry-id");
        reply_id(op, header.max_deleted_entry_id);
        reply_name(op, "entries-added");
        reply_int(op.sink(), header.entries_added);
        reply_name(op, "recorded-first-entry-id");
        reply_id(op, first);
        reply_name(op, "groups");
        reply_int(op.sink(), groups ? groups->groups.size() : 0);
        reply_name(op, "first-entry");
        if (first_entry.empty())
            reply_null(op.sink(), op.resp3());
        else
            reply_entry(op, first_entry.front(), false);
        reply_name(op, "last-entry");
        if (last_entry.empty())
            reply_null(op.sink(), op.resp3());
        else
            reply_entry(op, last_entry.front(), false);
        return;
    }
    reply_info_header(op, 9);
    reply_name(op, "length");
    reply_int(op.sink(), length);
    reply_name(op, "radix-tree-keys");
    reply_int(op.sink(), tree_keys);
    reply_name(op, "radix-tree-nodes");
    reply_int(op.sink(), tree_nodes);
    reply_name(op, "last-generated-id");
    reply_id(op, header.last_id);
    reply_name(op, "max-deleted-entry-id");
    reply_id(op, header.max_deleted_entry_id);
    reply_name(op, "entries-added");
    reply_int(op.sink(), header.entries_added);
    reply_name(op, "recorded-first-entry-id");
    reply_id(op, first);
    reply_name(op, "entries");
    std::vector<StreamOwnedEntry> entries;
    if (!stream_object_collect(object, {}, false, count, false, entries)) {
        reply_err(op.sink(), "ERR corrupt stream encoding");
        return;
    }
    reply_array_header(op.sink(), entries.size());
    for (const StreamOwnedEntry& entry : entries) reply_entry(op, entry, false);
    reply_name(op, "groups");
    reply_array_header(op.sink(), groups ? groups->groups.size() : 0);
    if (groups)
        for (const auto& [name, group] : groups->groups)
            reply_group_info(op, object, header, name, group, true, count);
}

static const CommandSpec /* TOMO_TOOL_BIND kTable */ kTable[] = {
    {"XGROUP", 2, -1, CmdFlags::Write | CmdFlags::CursorShard | CmdFlags::SubcmdRoute,
     cmd_xgroup<false>, 2, 2, 1, notify_handler<cmd_xgroup<true>>},
    {"XREADGROUP", 7, -1,
     CmdFlags::Write | CmdFlags::Blocking | CmdFlags::MultiShard | CmdFlags::CursorShard |
         CmdFlags::StreamRoute,
     cmd_xreadgroup<false>, 0, 0, 0, cmd_xreadgroup<true>},
    {"XACK", 4, -1, CmdFlags::Write, cmd_xack<false>, 1, 1, 1, cmd_xack<true>},
    {"XPENDING", 3, -1, CmdFlags::Readonly, cmd_xpending<false>, 1, 1, 1, cmd_xpending<true>},
    {"XCLAIM", 6, -1, CmdFlags::Write, cmd_xclaim<false>, 1, 1, 1, cmd_xclaim<true>},
    {"XAUTOCLAIM", 6, 9, CmdFlags::Write, cmd_xautoclaim<false>, 1, 1, 1, cmd_xautoclaim<true>},
    {"XSETID", 3, 7, CmdFlags::Write | CmdFlags::DenyOom, cmd_xsetid<false>, 1, 1, 1,
     notify_handler<cmd_xsetid<true>>},
    // STREAM is variadic in Redis. Its handler looks up the key before parsing
    // the tail, so an outer maximum would incorrectly mask missing/wrong-type keys.
    {"XINFO", 2, -1, CmdFlags::Readonly | CmdFlags::CursorShard | CmdFlags::SubcmdRoute,
     cmd_xinfo<false>, 2, 2, 1, cmd_xinfo<true>},
};

}  // namespace

ReclaimResult StreamVal::reclaim_one() {
    if (pins) return ReclaimResult::Pinned;
    if (!nodes.empty())
        nodes.pop_back();
    else if (!head_fields.empty())
        head_fields.pop_back();
    else if (!tail_fields.empty())
        tail_fields.pop_back();
    else {
        auto* state = static_cast<StreamGroups*>(groups);
        if (!state || state->groups.empty()) return ReclaimResult::Empty;
        auto& group = state->groups.begin()->second;
        // No row is taken out of its consumer's index here: nothing reads an index of a group
        // that is being reclaimed, and the consumers go after the last row.
        if (!group.pending.empty())
            group.pending.erase(group.pending.begin());
        else if (!group.consumers.empty())
            group.consumers.erase(group.consumers.begin());
        else
            state->groups.erase(state->groups.begin());
    }
    return ReclaimResult::Progress;
}

StreamVal::~StreamVal() {
    if (pins) stream_pins_keep(*this);
    stream_groups_destroy(groups);
}

void stream_groups_destroy(void* groups) { delete static_cast<StreamGroups*>(groups); }

uint64_t stream_groups_allocation_bytes(const void* opaque) {
    const auto* groups = static_cast<const StreamGroups*>(opaque);
    return groups ? groups->bytes_ : 0;
}

StreamGroupProbe stream_group_probe(Shard& shard, Slice key, uint64_t hash, Slice group_name) {
    KvObj* object =
        shard.notify_carrier() ? shard.store_find<true>(hash, key) : shard.store().find(hash, key);
    if (!object) return StreamGroupProbe::MissingGroup;
    if (static_cast<Type>(object->type) != Type::Stream) return StreamGroupProbe::WrongType;
    const StreamGroup* group = find_group(object, group_name);
    if (!group) return StreamGroupProbe::MissingGroup;
    return stream_object_has_live_after(object, group->last_delivered) ? StreamGroupProbe::Ready
                                                                       : StreamGroupProbe::Empty;
}

StreamGroupProbe stream_group_prepare_waiter(Shard& shard, Slice key, uint64_t hash,
                                             Slice group_name, Slice consumer_name) {
    KvObj* object =
        shard.notify_carrier() ? shard.store_find<true>(hash, key) : shard.store().find(hash, key);
    if (!object) return StreamGroupProbe::MissingGroup;
    if (static_cast<Type>(object->type) != Type::Stream) return StreamGroupProbe::WrongType;
    StreamGroups* groups = groups_of(object);
    StreamGroup* group = find_group(object, group_name);
    if (!group) return StreamGroupProbe::MissingGroup;
    bool created;
    try {
        GroupEdit edit(shard, object, *group, consumer_name, shard.now_ms());
        created = edit.created;
        edit.commit(*groups);
    } catch (const GroupEdit::Limit&) {
        return StreamGroupProbe::Oom;
    } catch (const std::bad_alloc&) {
        return StreamGroupProbe::Oom;
    }
    // The blocked command may stay parked indefinitely. Creation is already visible,
    // so publish on the owner maintenance route instead of waiting for its reply.
    if (created) notify_implicit_consumer(shard, nullptr, key);
    return stream_object_has_live_after(object, group->last_delivered) ? StreamGroupProbe::Ready
                                                                       : StreamGroupProbe::Empty;
}

void stream_xreadgroup_reply_nogroup(Op& op) {
    StreamXreadGroupArgs parsed;
    if (stream_parse_xreadgroup(op, parsed))
        reply_nogroup(op, op.arg(parsed.key_arg), op.arg(parsed.group_arg), true);
}

bool stream_xreadgroup_execute(Shard& shard, Op& op, bool may_block) try {
    StreamXreadGroupArgs parsed;
    if (!stream_parse_xreadgroup(op, parsed)) return true;
    const Slice key = op.arg(parsed.key_arg);
    const uint64_t hash = FlatStore::hash_key(key);
    KvObj* object = (op.spec->flags & CmdFlags::NotifySelected)
                        ? shard.store_find_read<true>(hash, key)
                        : shard.store_find_read<false>(hash, key);
    if (!object) {
        reply_nogroup(op, key, op.arg(parsed.group_arg), true);
        return true;
    }
    if (!obj_type_check(object, Type::Stream, op.sink())) return true;
    StreamGroups* groups = groups_of(object);
    StreamGroup* group = find_group(object, op.arg(parsed.group_arg));
    if (!group) {
        reply_nogroup(op, key, op.arg(parsed.group_arg), true);
        return true;
    }
    const Slice start = op.arg(parsed.id_arg);
    if (start.sv() == "$" || start.sv() == "+") {
        char error[] =
            "ERR The ? ID is meaningless in the context of XREADGROUP: you want to "
            "read the history of this consumer by specifying a proper ID, or use "
            "the > ID to get new messages. The ? ID would just return an empty "
            "result set.";
        std::replace(std::begin(error), std::end(error), '?', start.p[0]);
        reply_err(op.sink(), error);
        return true;
    }
    const int64_t now = shard.now_ms();
    GroupEdit edit(shard, object, *group, op.arg(parsed.consumer_arg), now);
    auto publish = [&] {
        edit.commit(*groups);
        if (edit.created && (op.spec->flags & CmdFlags::NotifySelected))
            notify_implicit_consumer(shard, &op, key);
    };
    std::vector<StreamOwnedEntry> entries;
    if (parsed.new_entries) {
        if (!stream_object_collect(object, group->last_delivered, true, parsed.count, false,
                                   entries)) {
            reply_err(op.sink(), "ERR out of memory");
            return true;
        }
        if (entries.empty()) {
            publish();
            if (parsed.block && may_block) return false;
            reply_null_array(op.sink(), op.resp3());
            return true;
        }
        if (!parsed.noack) {
            for (const auto& entry : entries) edit.deliver(entry.id, now, 1);
            edit.consumer.active_time = now;
        }
        const StreamVal& value = *stream_value(object);
        for (const StreamOwnedEntry& entry : entries) {
            // Preserve an explicit ENTRIESREAD counter when it is usable. XDEL,
            // XTRIM, XSETID and XCLAIM LASTID are all reflected in these guards;
            // reloaded groups use the same metadata, with no new derived state.
            if (edit.entries_read != -1 && id_compare(edit.cursor, value.first_id) >= 0 &&
                !tombstones_after(value, edit.cursor)) {
                // Redis exposes the wrapped counter after ENTRIESREAD INT64_MAX.
                // Use modulo arithmetic without signed overflow; only -1 is unknown.
                edit.entries_read =
                    std::bit_cast<int64_t>(static_cast<uint64_t>(edit.entries_read) + 1);
            } else if (value.header.entries_added) {
                edit.entries_read = infer_entries_read(value, entry.id);
            }
            edit.cursor = entry.id;
        }
        publish();
        reply_stream_entries(op, key, entries, false);
        return true;
    }

    StreamID cursor{};
    if (!stream_parse_id(op.arg(parsed.id_arg), cursor)) {
        invalid_id(op);
        return true;
    }
    try {
        // The consumer's own rows after the ID, from its own index. The edit stages every
        // change, so the index stands still until the commit.
        for (StreamPendingRow* row = edit.mine->second.pending.after(cursor); row;
             row = ConsumerPending::next(row)) {
            if (parsed.count && entries.size() >= parsed.count) break;
            StreamOwnedEntry entry;
            bool found = false;
            if (!stream_object_find(object, row->first, entry, found)) {
                reply_err(op.sink(), "ERR corrupt stream encoding");
                return true;
            }
            if (!found) {
                entry.id = row->first;
                entry.deleted = true;
            }
            // An entry that is gone is reported with its ID alone, and was not delivered again:
            // its row keeps its time and its count, as in Redis.
            if (!entry.deleted) edit.deliver(row->first, now, row->second.delivery_count + 1);
            entries.push_back(std::move(entry));
        }
    } catch (const std::bad_alloc&) {
        reply_err(op.sink(), "ERR out of memory");
        return true;
    }
    publish();
    reply_stream_entries(op, key, entries, true);
    return true;
} catch (const GroupEdit::Limit&) {
    reply_maxmemory_oom(op);
    return true;
} catch (const std::bad_alloc&) {
    reply_err(op.sink(), "ERR out of memory");
    return true;
}

namespace {

uint64_t groups_encoded_size(const StreamGroups* groups) {
    uint64_t total = 4;
    if (!groups) return total;
    for (const auto& [name, group] : groups->groups) {
        total += 4 + name.size() + 16 + 8 + 4;
        for (const auto& [consumer_name, consumer] : group.consumers) {
            (void)consumer;
            total += 4 + consumer_name.size() + 16;
        }
        total += 4;
        for (const auto& [id, pending] : group.pending) {
            (void)id;
            total += 16 + 4 + pending.consumer->first.size() + 16;
        }
    }
    return total;
}

struct GroupSave final : SnapshotSaveCursor::State {
    enum Phase { Count, Header, Consumer, PendingCount, Pending } phase = Count;
    decltype(StreamGroups::groups)::const_iterator group;
    ConsumerMap::const_iterator consumer;
    PendingMap::const_iterator pending;
};

bool read_u32(const uint8_t*& p, size_t& left, uint32_t& value) {
    if (left < 4) return false;
    value = snapshot_get_u32(p);
    p += 4;
    left -= 4;
    return true;
}
bool read_u64(const uint8_t*& p, size_t& left, uint64_t& value) {
    if (left < 8) return false;
    value = snapshot_get_u64(p);
    p += 8;
    left -= 8;
    return true;
}
bool read_string(const uint8_t*& p, size_t& left, std::string& value) {
    uint32_t size = 0;
    if (!read_u32(p, left, size) || left < size) return false;
    value.assign(reinterpret_cast<const char*>(p), size);
    p += size;
    left -= size;
    return true;
}

}  // namespace

uint64_t stream_groups_snapshot_size(const void* groups) {
    return groups_encoded_size(static_cast<const StreamGroups*>(groups));
}

bool stream_groups_snapshot_emit(const void* opaque, SnapshotSaveCursor& cursor,
                                 SnapshotElementEmitter& e) {
    const auto* groups = static_cast<const StreamGroups*>(opaque);
    if (!groups || groups->groups.empty()) {
        e.put_u32(0);
        return true;
    }
    if (!cursor.state) cursor.state = std::make_unique<GroupSave>();
    auto& pos = static_cast<GroupSave&>(*cursor.state);
    const auto string = [&](const std::string& s) {
        return e.put_u32(s.size()) && e.put(s.data(), s.size());
    };
    if (pos.phase == GroupSave::Count) {
        if (!e.put_u32(groups->groups.size())) return true;
        pos.group = groups->groups.begin();
        pos.phase = GroupSave::Header;
        e.next(0);
    }
    while (pos.group != groups->groups.end() && e.out < e.cap) {
        const auto& [name, group] = *pos.group;
        switch (pos.phase) {
            case GroupSave::Header:
                if (!string(name) || !e.put_u64(group.last_delivered.ms) ||
                    !e.put_u64(group.last_delivered.seq) || !e.put_u64(group.entries_read) ||
                    !e.put_u32(group.consumers.size()))
                    return true;
                pos.consumer = group.consumers.begin();
                pos.phase = GroupSave::Consumer;
                break;
            case GroupSave::Consumer: {
                if (pos.consumer == group.consumers.end()) {
                    pos.phase = GroupSave::PendingCount;
                    break;
                }
                const auto& [who, consumer] = *pos.consumer;
                if (!string(who) || !e.put_u64(consumer.seen_time) ||
                    !e.put_u64(consumer.active_time))
                    return true;
                ++pos.consumer;
                break;
            }
            case GroupSave::PendingCount:
                if (!e.put_u32(group.pending.size())) return true;
                pos.pending = group.pending.begin();
                pos.phase = GroupSave::Pending;
                break;
            case GroupSave::Pending: {
                if (pos.pending == group.pending.end()) {
                    ++pos.group;
                    pos.phase = GroupSave::Header;
                    break;
                }
                const auto& [id, pending] = *pos.pending;
                if (!e.put_u64(id.ms) || !e.put_u64(id.seq) || !string(pending.consumer->first) ||
                    !e.put_u64(pending.delivery_time) || !e.put_u64(pending.delivery_count))
                    return true;
                ++pos.pending;
                break;
            }
            default:
                return false;
        }
        e.next(0);
    }
    return true;
}

bool stream_groups_snapshot_load(StreamVal& stream, Slice payload) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(payload.p);
    size_t left = payload.n;
    uint32_t group_count = 0;
    if (!read_u32(p, left, group_count)) return false;
    if (!group_count) return left == 0;
    auto* groups = new (std::nothrow) StreamGroups;
    if (!groups) return false;
    try {
        for (uint32_t g = 0; g < group_count; g++) {
            std::string name;
            uint64_t ms = 0, seq = 0, entries_read = 0;
            uint32_t consumer_count = 0, pending_count = 0;
            if (!read_string(p, left, name) || !read_u64(p, left, ms) || !read_u64(p, left, seq) ||
                !read_u64(p, left, entries_read) || !read_u32(p, left, consumer_count)) {
                delete groups;
                return false;
            }
            StreamGroup fresh_group;
            fresh_group.last_delivered = {ms, seq};
            fresh_group.entries_read = static_cast<int64_t>(entries_read);
            const auto [group_position, group_inserted] =
                groups->groups.emplace(std::move(name), std::move(fresh_group));
            if (!group_inserted) {
                delete groups;
                return false;
            }
            StreamGroup& group = group_position->second;
            groups->note_insert(group_allocation_bytes(group_position->first, group));
            for (uint32_t c = 0; c < consumer_count; c++) {
                std::string consumer_name;
                uint64_t seen = 0, active = 0;
                if (!read_string(p, left, consumer_name) || !read_u64(p, left, seen) ||
                    !read_u64(p, left, active)) {
                    delete groups;
                    return false;
                }
                const auto [consumer_position, consumer_inserted] = group.consumers.emplace(
                    std::move(consumer_name),
                    StreamConsumer{static_cast<int64_t>(seen), static_cast<int64_t>(active), {}});
                if (!consumer_inserted) {
                    delete groups;
                    return false;
                }
                groups->note_insert(consumer_allocation_bytes(consumer_position->first));
            }
            if (!read_u32(p, left, pending_count)) {
                delete groups;
                return false;
            }
            for (uint32_t n = 0; n < pending_count; n++) {
                StreamID id;
                uint32_t length;
                if (!read_u64(p, left, id.ms) || !read_u64(p, left, id.seq) ||
                    !read_u32(p, left, length) || length > left) {
                    delete groups;
                    return false;
                }
                const std::string_view consumer(reinterpret_cast<const char*>(p), length);
                p += length;
                left -= length;
                uint64_t delivery = 0, deliveries = 0;
                if (!read_u64(p, left, delivery) || !read_u64(p, left, deliveries)) {
                    delete groups;
                    return false;
                }
                const auto identity = group.consumers.find(consumer);
                if (identity == group.consumers.end()) {
                    delete groups;
                    return false;
                }
                const auto [pending_position, pending_inserted] = group.pending.emplace(
                    id, StreamPending{&*identity, static_cast<int64_t>(delivery), deliveries});
                if (!pending_inserted) {
                    delete groups;
                    return false;
                }
                identity->second.pending.insert(&*pending_position);
                groups->note_insert(pending_allocation_bytes());
            }
        }
    } catch (const std::bad_alloc&) {
        delete groups;
        return false;
    }
    if (left || groups->bytes_ != recompute_groups_allocation_bytes(*groups)) {
        delete groups;
        return false;
    }
    stream.groups = groups;
    return true;
}

CommandTable stream_group_command_table() { return {kTable, sizeof(kTable) / sizeof(kTable[0])}; }

}  // namespace tomo
