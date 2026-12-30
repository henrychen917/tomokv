// t_stream.h -- narrow cross-shard/blocking surface for the stream owner lane.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "../base/slice.h"
#include "../store/typeval.h"

namespace tomo {

class KvObj;
class Op;
class Shard;

struct StreamXreadArgs {
    uint32_t first_key = 0;
    uint32_t key_count = 0;
    uint32_t first_id = 0;
    uint64_t count = 0;  // zero = unlimited
    int64_t deadline_ms = 0;
    bool block = false;
};

struct StreamXreadGroupArgs {
    uint32_t group_arg = 0;
    uint32_t consumer_arg = 0;
    uint32_t key_arg = 0;
    uint32_t id_arg = 0;
    uint64_t count = 0;  // zero = unlimited
    int64_t deadline_ms = 0;
    bool block = false;
    bool noack = false;
    bool new_entries = false;
};

struct StreamOwnedEntry {
    StreamID id{};
    bool deleted = false;
    std::vector<std::string> fields;
    std::vector<std::string> values;
};

// Valid only for the duration of a StreamMergeVisit callback.
struct StreamBorrowedEntry {
    StreamID id{};
    bool deleted = false;
    const std::vector<Slice>* fields = nullptr;
    const std::vector<Slice>* values = nullptr;
};

using StreamMergeNext = bool (*)(void* context, StreamID& target);
using StreamMergeVisit = void (*)(void* context, const StreamID& target,
                                  const StreamBorrowedEntry* entry);

enum class StreamReadResult : uint8_t { Empty, Ready, Missing, WrongType, Oom, Corrupt };

bool stream_parse_xread(Op& op, StreamXreadArgs& parsed);
bool stream_parse_xreadgroup(Op& op, StreamXreadGroupArgs& parsed);
// Absolute argument index, or zero when there is no STREAMS tail.
uint32_t stream_xreadgroup_first_key(const Op& op, uint32_t command);
bool stream_xread_has_block_option(const Op& op);
// The one reader of a stream ID, for every command, with the grammar of Redis: at most 127 bytes,
// <ms> or <ms>-<seq>, each a number as string2ull reads it. That takes canonical digits and also
// what strtoull takes as a whole: blanks or a plus sign in front, leading zeros. A command that
// accepts the ends of the ID space passes `ends` for `-` and `+`; XADD passes `next_seq` and hears
// there that the sequence was given as `*`.
bool stream_parse_id(Slice text, StreamID& id, uint64_t missing_seq = 0, bool ends = false,
                     bool* next_seq = nullptr);
// A bound of an interval, `(` in front for an open one. Both answer an invalid one.
bool stream_parse_range_start(Op& op, Slice input, StreamID& id);
bool stream_parse_range_end(Op& op, Slice input, StreamID& id);
bool stream_parse_xread_id(Slice input, StreamID& id, bool& latest);
bool stream_object_last_id(const KvObj* object, StreamID& id);
// Resolve the $/+-only cursor produced by stream_parse_xread_id on its owner.
bool stream_resolve_xread_id(const KvObj* object, StreamID& cursor);
bool stream_object_has_live_after(const KvObj* object, const StreamID& cursor);
bool stream_object_header(KvObj* object, StreamHeader& header);
bool stream_object_update_header(KvObj* object, const StreamHeader& header);
uint64_t stream_object_live_length(KvObj* object);
uint64_t stream_object_physical_length(KvObj* object);
bool stream_object_first_live(KvObj* object, StreamID& id);
bool stream_object_last_live(KvObj* object, StreamID& id);
bool stream_object_collect(KvObj* object, const StreamID& start, bool exclusive, uint64_t count,
                           bool include_deleted, std::vector<StreamOwnedEntry>& entries);
bool stream_object_find(KvObj* object, const StreamID& id, StreamOwnedEntry& entry, bool& found);
// Merge strictly increasing IDs supplied by next with the ordered physical stream. visit receives
// nullptr when a target has no physical record; tombstones are returned as deleted entries.
bool stream_object_merge_scan(KvObj* object, void* context, StreamMergeNext next,
                              StreamMergeVisit visit);
bool stream_force_external(Shard& shard, Op& op, KvObj*& object, bool notify);
bool stream_create_empty_external(Shard& shard, Op& op, bool notify, KvObj*& object);

enum class StreamGroupProbe : uint8_t {
    Empty,
    Ready,
    MissingGroup,
    WrongType,
    Corrupt,
    Oom,
};
StreamGroupProbe stream_group_probe(Shard& shard, Slice key, uint64_t hash, Slice group);
StreamGroupProbe stream_group_prepare_waiter(Shard& shard, Slice key, uint64_t hash, Slice group,
                                             Slice consumer);
bool stream_xreadgroup_execute(Shard& shard, Op& op, bool may_block = true);
void stream_xreadgroup_reply_nogroup(Op& op);

struct SnapshotSaveCursor;
struct SnapshotElementEmitter;
bool stream_groups_snapshot_emit(const void* groups, SnapshotSaveCursor& cursor,
                                 SnapshotElementEmitter& emitter);
uint64_t stream_groups_snapshot_size(const void* groups);
bool stream_groups_snapshot_load(StreamVal& stream, Slice payload);

// Payload is a lane-owned binary gather format. It is decoded only after every shard completes;
// no value bytes are borrowed across owner boundaries.
StreamReadResult stream_xread_gather(Shard& shard, Slice key, uint64_t hash, const StreamID& cursor,
                                     bool latest, uint64_t count, std::vector<uint8_t>& payload,
                                     const StreamID* upper_bound = nullptr);
// The same from a stream that the caller has already found. A second search for the key can find another version: a
// transaction is decided by any worker, also between two steps of this one.
StreamReadResult stream_xread_collect(KvObj* object, const StreamID& cursor, bool latest,
                                      uint64_t count, std::vector<uint8_t>& payload,
                                      const StreamID* upper_bound = nullptr);
bool stream_reply_xread_payload(Op& op, Slice key, const std::vector<uint8_t>& payload);

}  // namespace tomo
