// t_stream.cc -- Redis-compatible phase-1 streams.
//
// Small streams are a header record plus packed records in the KvObj tail. Expanded streams are
// Compact macro nodes indexed by a sorted {base ID,node} vector. There is one record codec and one
// range emitter for XRANGE/XREVRANGE/XREAD; neither representation leaks into command semantics.
#include "long_reply.h"
#include "command.h"
#include "blocking.h"
#include "notify.h"
#include "t_stream.h"
#include "../core/shard.h"
#include "../core/signal.h"
#include "../exec/op.h"
#include "../net/resp.h"
#include "../snapshot/format.h"
#include "../store/kvobj.h"

#include <map>
#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>
#include <string>
#include <utility>
#include <vector>

namespace tomo {

void reply_maxmemory_oom(Op& op);

namespace {

constexpr uint8_t kDeleted = 1u << 0;
constexpr uint8_t kSameFields = 1u << 1;
constexpr uint32_t kHeaderBytes = sizeof(StreamHeader);

int id_compare(const StreamID& a, const StreamID& b) {
    if (a.ms != b.ms) return a.ms < b.ms ? -1 : 1;
    if (a.seq != b.seq) return a.seq < b.seq ? -1 : 1;
    return 0;
}
bool id_equal(const StreamID& a, const StreamID& b) { return id_compare(a, b) == 0; }
bool id_zero(const StreamID& id) { return id.ms == 0 && id.seq == 0; }

bool id_increment(StreamID& id) {
    if (id.seq != UINT64_MAX) {
        id.seq++;
        return true;
    }
    if (id.ms == UINT64_MAX) return false;
    id.ms++;
    id.seq = 0;
    return true;
}

bool id_decrement(StreamID& id) {
    if (id.seq) {
        id.seq--;
        return true;
    }
    if (!id.ms) return false;
    id.ms--;
    id.seq = UINT64_MAX;
    return true;
}

// Numeric OPTIONS (COUNT, MAXLEN, LIMIT, BLOCK) take string2ll's canonical spelling: no blanks, no
// plus sign, no leading zeros, no "-0". Stream IDs have a grammar of their own: stream_parse_id.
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

void reply_invalid_stream_id(Op& op) {
    reply_err(op.sink(), "ERR Invalid stream ID specified as stream command argument");
}

template <typename Buf>
void reply_id_to(Buf& sink, const StreamID& id) {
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

void encode_uleb(std::string& out, uint64_t value) {
    while (value >= 0x80) {
        out.push_back(static_cast<char>((value & 0x7f) | 0x80));
        value >>= 7;
    }
    out.push_back(static_cast<char>(value));
}

bool decode_uleb(Slice input, uint32_t& pos, uint64_t& value) {
    value = 0;
    for (uint32_t count = 0, shift = 0; count < 10 && pos < input.n; count++, shift += 7) {
        const uint8_t byte = static_cast<uint8_t>(input.p[pos++]);
        if (shift == 63 && (byte & 0xfe)) return false;
        value |= static_cast<uint64_t>(byte & 0x7f) << shift;
        if (!(byte & 0x80)) return true;
    }
    return false;
}

struct RecordView {
    StreamID id{};
    uint8_t flags = 0;
    uint32_t flags_offset = 0;
    std::vector<Slice> fields;
    std::vector<Slice> values;
};

struct OwnedRecord {
    StreamID id{};
    bool deleted = false;
    std::vector<std::string> fields;
    std::vector<std::string> values;
};

// A tail deletion needs only the ID and tombstone flag. It must not
// allocate a field dictionary after the deletion has already taken effect.
bool decode_prefix(Slice payload, const StreamID& previous_id, RecordView& out, uint32_t& pos) {
    uint64_t ms_delta = 0, seq_delta = 0;
    if (!decode_uleb(payload, pos, ms_delta) || !decode_uleb(payload, pos, seq_delta) ||
        pos >= payload.n)
        return false;
    if (ms_delta > UINT64_MAX - previous_id.ms) return false;
    out.id.ms = previous_id.ms + ms_delta;
    if (ms_delta == 0) {
        if (seq_delta > UINT64_MAX - previous_id.seq) return false;
        out.id.seq = previous_id.seq + seq_delta;
    } else {
        out.id.seq = seq_delta;
    }
    out.flags_offset = pos;
    out.flags = static_cast<uint8_t>(payload.p[pos++]);
    return !(out.flags & ~(kDeleted | kSameFields));
}

bool decode_record(Slice payload, const StreamID& previous_id,
                   const std::vector<Slice>& previous_fields, RecordView& out) {
    uint32_t pos = 0;
    uint64_t nfields = 0;
    if (!decode_prefix(payload, previous_id, out, pos)) return false;
    if (!decode_uleb(payload, pos, nfields) || nfields > UINT32_MAX) return false;
    out.fields.clear();
    out.values.clear();
    try {
        out.fields.reserve(static_cast<size_t>(nfields));
        out.values.reserve(static_cast<size_t>(nfields));
        if (out.flags & kSameFields) {
            if (previous_fields.size() != nfields) return false;
            out.fields.assign(previous_fields.begin(), previous_fields.end());
        } else {
            for (uint64_t i = 0; i < nfields; i++) {
                uint64_t len = 0;
                if (!decode_uleb(payload, pos, len) || len > payload.n - pos) return false;
                out.fields.push_back(Slice(payload.p + pos, static_cast<uint32_t>(len)));
                pos += static_cast<uint32_t>(len);
            }
        }
        for (uint64_t i = 0; i < nfields; i++) {
            uint64_t len = 0;
            if (!decode_uleb(payload, pos, len) || len > payload.n - pos) return false;
            out.values.push_back(Slice(payload.p + pos, static_cast<uint32_t>(len)));
            pos += static_cast<uint32_t>(len);
        }
    } catch (const std::bad_alloc&) {
        return false;
    }
    return pos == payload.n;
}

bool fields_equal(const std::vector<std::string>& prior, Op& op, uint32_t first_field) {
    const uint32_t count = (op.argc() - first_field) / 2;
    if (prior.size() != count) return false;
    for (uint32_t i = 0; i < count; i++)
        if (!(Slice(prior[i].data(), static_cast<uint32_t>(prior[i].size())) ==
              op.arg(first_field + i * 2)))
            return false;
    return true;
}

bool encode_record_from_op(const StreamID& id, const StreamID& previous_id, Op& op,
                           uint32_t first_field, const std::vector<std::string>& previous_fields,
                           bool first_in_node, std::string& out) {
    out.clear();
    const uint64_t ms_delta = id.ms - previous_id.ms;
    const uint64_t seq_delta = ms_delta ? id.seq : id.seq - previous_id.seq;
    encode_uleb(out, ms_delta);
    encode_uleb(out, seq_delta);
    const bool same = !first_in_node && fields_equal(previous_fields, op, first_field);
    out.push_back(static_cast<char>(same ? kSameFields : 0));
    const uint32_t nfields = (op.argc() - first_field) / 2;
    encode_uleb(out, nfields);
    if (!same)
        for (uint32_t i = 0; i < nfields; i++) {
            const Slice field = op.arg(first_field + i * 2);
            encode_uleb(out, field.n);
            out.append(field.p, field.n);
        }
    for (uint32_t i = 0; i < nfields; i++) {
        const Slice value = op.arg(first_field + i * 2 + 1);
        encode_uleb(out, value.n);
        out.append(value.p, value.n);
    }
    return out.size() <= UINT32_MAX;
}

bool encode_owned_record(const OwnedRecord& record, const StreamID& previous_id,
                         const std::vector<std::string>& previous_fields, bool first_in_node,
                         std::string& out) {
    out.clear();
    const uint64_t ms_delta = record.id.ms - previous_id.ms;
    const uint64_t seq_delta = ms_delta ? record.id.seq : record.id.seq - previous_id.seq;
    encode_uleb(out, ms_delta);
    encode_uleb(out, seq_delta);
    const bool same = !first_in_node && record.fields == previous_fields;
    out.push_back(static_cast<char>((record.deleted ? kDeleted : 0) | (same ? kSameFields : 0)));
    encode_uleb(out, record.fields.size());
    if (!same)
        for (const std::string& field : record.fields) {
            encode_uleb(out, field.size());
            out.append(field);
        }
    for (const std::string& value : record.values) {
        encode_uleb(out, value.size());
        out.append(value);
    }
    return out.size() <= UINT32_MAX;
}

auto header_bytes(const StreamHeader& header) {
    std::array<char, kHeaderBytes> bytes{};
    auto* out = reinterpret_cast<uint8_t*>(bytes.data());
    snapshot_put_u64(out, header.base_id.ms);
    snapshot_put_u64(out + 8, header.base_id.seq);
    snapshot_put_u64(out + 16, header.last_id.ms);
    snapshot_put_u64(out + 24, header.last_id.seq);
    snapshot_put_u64(out + 32, header.max_deleted_entry_id.ms);
    snapshot_put_u64(out + 40, header.max_deleted_entry_id.seq);
    snapshot_put_u64(out + 48, header.entries_added);
    return bytes;
}

bool compact_header(CompactView compact, StreamHeader& header) {
    Compact::Entry entry;
    if (!compact.at(0, entry) || entry.value.n != kHeaderBytes) return false;
    const auto* in = reinterpret_cast<const uint8_t*>(entry.value.p);
    header.base_id = {snapshot_get_u64(in), snapshot_get_u64(in + 8)};
    header.last_id = {snapshot_get_u64(in + 16), snapshot_get_u64(in + 24)};
    header.max_deleted_entry_id = {snapshot_get_u64(in + 32), snapshot_get_u64(in + 40)};
    header.entries_added = snapshot_get_u64(in + 48);
    return true;
}

bool object_header(KvObj* object, StreamHeader& header) {
    if (!object || static_cast<Type>(object->type) != Type::Stream) return false;
    CollectionRef stream(object);
    if (stream.is_embedded()) return compact_header(stream.compact(), header);
    header = stream.external_as<StreamVal>()->header;
    return true;
}

bool update_object_header(KvObj* object, const StreamHeader& header) {
    CollectionRef stream(object);
    if (!stream.is_embedded()) {
        StreamVal* value = stream.external_as<StreamVal>();
        value->header = header;
        // Legacy snapshots can still contain an externally owned Compact log.
        // Keep its header authoritative until the append path promotes it.
        if (stream.encoding() == CollectionEncoding::Compact) {
            Compact::Entry entry;
            if (!stream.compact().at(0, entry)) return false;
            const auto bytes = header_bytes(header);
            if (!stream.replace(entry, Slice(bytes.data(), static_cast<uint32_t>(bytes.size()))))
                return false;
        }
        return true;
    }
    Compact::Entry entry;
    if (!stream.compact().at(0, entry)) return false;
    const auto bytes = header_bytes(header);
    if (!stream.replace(entry, Slice(bytes.data(), static_cast<uint32_t>(bytes.size()))))
        return false;
    return true;
}

template <typename Fn>
bool scan_compact(CompactView compact, const StreamID& base, Fn&& fn,
                  const std::vector<std::string>* base_fields = nullptr) {
    // The entry, and the one before it that it is encoded against. They change places: to copy the ID and the
    // field names from one to the other costs more than to decode an entry.
    RecordView views[2];
    RecordView *record = &views[0], *previous = &views[1];
    previous->id = base;
    if (base_fields) {
        try {
            previous->fields.reserve(base_fields->size());
            for (const std::string& field : *base_fields)
                previous->fields.emplace_back(field.data(), static_cast<uint32_t>(field.size()));
        } catch (const std::bad_alloc&) {
            return false;
        }
    }
    for (uint32_t i = 1; i < compact.size(); i++) {
        Compact::Entry raw;
        if (!compact.at(i, raw) ||
            !decode_record(raw.value, previous->id, previous->fields, *record))
            return false;
        if (!fn(raw, *record)) return true;
        std::swap(record, previous);
    }
    return true;
}

// Approximate trimming exposes macro-node boundaries. Redis rolls a node using the
// listpack's current encoded size plus the raw incoming field/value bytes, even though our
// records use Compact. Compute that wire size without changing the native representation.
uint64_t stream_lp_integer_bytes(int64_t value) {
    if (value >= 0 && value <= 127) return 2;
    if (value >= -4096 && value <= 4095) return 3;
    if (value >= INT16_MIN && value <= INT16_MAX) return 4;
    if (value >= -8388608 && value <= 8388607) return 5;
    if (value >= INT32_MIN && value <= INT32_MAX) return 6;
    return 10;
}

uint64_t stream_lp_string_bytes(Slice value) {
    int64_t integer = 0;
    if (parse_i64_option(value, integer)) return stream_lp_integer_bytes(integer);
    const uint64_t encoded = value.n + (value.n < 64 ? 1ull : value.n < 4096 ? 2ull : 5ull);
    return encoded + (encoded <= 127        ? 1
                      : encoded < 16383     ? 2
                      : encoded < 2097151   ? 3
                      : encoded < 268435455 ? 4
                                            : 5);
}

template <typename Field, typename Value>
uint64_t stream_lp_entry_bytes(const StreamID& id, const StreamID& master,
                               const std::vector<Slice>& master_fields, size_t count, Field field,
                               Value value) {
    bool same = master_fields.size() == count;
    for (size_t i = 0; same && i < count; i++) {
        const Slice item = field(i);
        same = master_fields[i].n == item.n && std::memcmp(master_fields[i].p, item.p, item.n) == 0;
    }
    uint64_t bytes = 2 + stream_lp_integer_bytes(static_cast<int64_t>(id.ms - master.ms)) +
                     stream_lp_integer_bytes(static_cast<int64_t>(id.seq - master.seq));
    if (!same) {
        bytes += stream_lp_integer_bytes(count);
        for (size_t i = 0; i < count; i++) bytes += stream_lp_string_bytes(field(i));
    }
    for (size_t i = 0; i < count; i++) bytes += stream_lp_string_bytes(value(i));
    return bytes + stream_lp_integer_bytes(count * (same ? 1 : 2) + (same ? 3 : 4));
}

bool stream_node_full(const StreamNode& node, uint64_t incoming_bytes, const StreamLimits& limits) {
    const uint64_t maximum =
        limits.node_max_bytes ? std::min<uint64_t>(limits.node_max_bytes, 1ull << 30) : 1ull << 30;
    return node.wire_bytes + incoming_bytes >= maximum ||
           (limits.node_max_entries && node.physical_entries >= limits.node_max_entries);
}

void stream_node_delete_count(StreamNode& node, uint64_t removed) {
    const uint64_t live = node.physical_entries - node.deleted_entries;
    node.wire_bytes = node.wire_bytes - stream_lp_integer_bytes(live) -
                      stream_lp_integer_bytes(node.deleted_entries) +
                      stream_lp_integer_bytes(live - removed) +
                      stream_lp_integer_bytes(node.deleted_entries + removed);
    node.deleted_entries += static_cast<uint32_t>(removed);
}

bool stream_node_rollover(CompactView compact, const StreamID& base,
                          const std::vector<std::string>* base_fields, uint64_t incoming_bytes,
                          const StreamLimits& limits, bool& roll) {
    roll = false;
    if (compact.size() <= 1) return true;
    if (limits.node_max_entries && compact.size() - 1 >= limits.node_max_entries) {
        roll = true;
        return true;
    }
    std::vector<Slice> master_fields;
    StreamID master{};
    uint64_t bytes = 7, live = 0, deleted = 0;
    if (!scan_compact(
            compact, base,
            [&](const Compact::Entry&, const RecordView& record) {
                if (master_fields.empty()) {
                    master = record.id;
                    master_fields = record.fields;
                    bytes +=
                        stream_lp_integer_bytes(master_fields.size()) + 2;  // fields, terminator
                    for (Slice field : master_fields) bytes += stream_lp_string_bytes(field);
                }
                bytes += stream_lp_entry_bytes(
                    record.id, master, master_fields, record.fields.size(),
                    [&](size_t i) { return record.fields[i]; },
                    [&](size_t i) { return record.values[i]; });
                if (record.flags & kDeleted)
                    deleted++;
                else
                    live++;
                return true;
            },
            base_fields))
        return false;
    bytes += stream_lp_integer_bytes(live) + stream_lp_integer_bytes(deleted);
    const uint64_t maximum =
        limits.node_max_bytes ? std::min<uint64_t>(limits.node_max_bytes, 1ull << 30) : 1ull << 30;
    roll = bytes + incoming_bytes >= maximum;
    return true;
}

uint64_t stream_append_raw_bytes(const Op& op, uint32_t first_field) {
    uint64_t bytes = 0;
    for (uint32_t i = first_field; i < op.argc(); i++) bytes += op.arg(i).n;
    return bytes;
}

template <typename Fn>
bool scan_object(KvObj* object, Fn&& fn) {
    CollectionRef stream(object);
    if (stream.encoding() == CollectionEncoding::Compact) {
        StreamHeader header;
        if (!compact_header(stream.compact(), header)) return false;
        return scan_compact(
            stream.compact(), header.base_id,
            [&](const Compact::Entry&, const RecordView& record) { return fn(record); });
    }
    StreamVal* value = stream.external_as<StreamVal>();
    bool keep_scanning = true;
    for (uint32_t i = 0; i < value->nodes.size(); i++) {
        StreamNode& node = value->nodes[i];
        if (!scan_compact(
                CompactView(&node.log), node.base_id,
                [&](const Compact::Entry&, const RecordView& record) {
                    keep_scanning = fn(record);
                    return keep_scanning;
                },
                i == 0 && !value->head_fields.empty() ? &value->head_fields : nullptr))
            return false;
        if (!keep_scanning) break;
    }
    return true;
}

bool own_record(const RecordView& view, OwnedRecord& out) {
    try {
        out = OwnedRecord{};
        out.id = view.id;
        out.deleted = (view.flags & kDeleted) != 0;
        out.fields.reserve(view.fields.size());
        out.values.reserve(view.values.size());
        for (Slice field : view.fields) out.fields.emplace_back(field.p, field.n);
        for (Slice value : view.values) out.values.emplace_back(value.p, value.n);
    } catch (const std::bad_alloc&) {
        return false;
    }
    return true;
}

bool collect_compact(CompactView compact, const StreamID& base, std::vector<OwnedRecord>& records,
                     const std::vector<std::string>* base_fields = nullptr) {
    records.clear();
    bool oom = false;
    const bool ok = scan_compact(
        compact, base,
        [&](const Compact::Entry&, const RecordView& view) {
            try {
                records.emplace_back();
            } catch (const std::bad_alloc&) {
                oom = true;
                return false;
            }
            if (!own_record(view, records.back())) {
                records.pop_back();
                oom = true;
                return false;
            }
            return true;
        },
        base_fields);
    return ok && !oom;
}

// The nodes of an expanded stream from the one that can hold `start` on. `after_node` is asked behind
// every node whether to go on; it is told where the next one begins, null behind the last.
template <typename Fn, typename After>
bool scan_nodes_from(StreamVal& value, const StreamID& start, Fn&& fn, After&& after_node) {
    if (value.index.empty()) return value.nodes.empty();
    const size_t at = value.index.after(start);
    uint32_t first_node = at ? static_cast<uint32_t>(at - 1) : 0;
    if (id_compare(value.nodes[first_node].last_id, start) < 0)
        ++first_node;  // it lies behind that node
    bool keep_scanning = true;
    for (uint32_t i = first_node; i < value.nodes.size(); i++) {
        StreamNode& node = value.nodes[i];
        if (!scan_compact(
                CompactView(&node.log), node.base_id,
                [&](const Compact::Entry&, const RecordView& record) {
                    keep_scanning = fn(record);
                    return keep_scanning;
                },
                i == 0 && !value.head_fields.empty() ? &value.head_fields : nullptr))
            return false;
        if (!keep_scanning || !after_node(node)) break;
    }
    return true;
}

// Expanded streams seek through the sorted macro-node index, then decode at most one node's
// prefix before reaching start. Embedded streams are deliberately bounded and scan directly.
template <typename Fn>
bool scan_object_from(KvObj* object, const StreamID& start, Fn&& fn) {
    CollectionRef stream(object);
    if (stream.encoding() == CollectionEncoding::Compact) {
        StreamHeader header;
        if (!compact_header(stream.compact(), header)) return false;
        return scan_compact(
            stream.compact(), header.base_id,
            [&](const Compact::Entry&, const RecordView& record) { return fn(record); });
    }
    return scan_nodes_from(*stream.external_as<StreamVal>(), start, fn,
                           [](const StreamNode&) { return true; });
}

// The same downwards, from the node that can hold `end`.
// The entries of a log from its last to its first. Each is encoded against the one before it, so all of them
// are decoded first: as views, for nobody changes the log meanwhile. Their vectors keep their room for the
// next log.
class BackwardLog {
    std::vector<RecordView> views_;

public:
    template <typename Fn>
    bool scan(CompactView log, const StreamID& base, const std::vector<std::string>* base_fields,
              bool& more, Fn&& fn) {
        size_t n = 0;
        if (!scan_compact(
                log, base,
                [&](const Compact::Entry&, const RecordView& record) {
                    if (n == views_.size()) views_.emplace_back();
                    RecordView& view = views_[n++];
                    view.fields = record.fields;
                    view.values = record.values;
                    view.flags = record.flags;
                    view.flags_offset = record.flags_offset;
                    view.id = record.id;  // last: it has just been written in two parts
                    return true;
                },
                base_fields))
            return false;
        for (more = true; more && n;) more = fn(views_[--n]);
        return true;
    }
};

template <typename Fn, typename After>
bool scan_nodes_reverse(StreamVal& value, const StreamID& end, BackwardLog& log, Fn&& fn,
                        After&& after_node) {
    if (value.index.empty()) return value.nodes.empty();
    const size_t at = value.index.after(end);
    if (!at) return true;
    uint32_t node_index = static_cast<uint32_t>(at - 1);
    for (;;) {
        StreamNode& node = value.nodes[node_index];
        bool more;
        if (!log.scan(CompactView(&node.log), node.base_id,
                      node_index == 0 && !value.head_fields.empty() ? &value.head_fields : nullptr,
                      more, fn))
            return false;
        if (!more || !after_node(node) || node_index == 0) return true;
        node_index--;
    }
}

template <typename Fn>
bool scan_object_reverse(KvObj* object, const StreamID& end, Fn&& fn) {
    CollectionRef stream(object);
    BackwardLog log;
    if (stream.encoding() == CollectionEncoding::Compact) {
        StreamHeader header;
        bool more;
        return compact_header(stream.compact(), header) &&
               log.scan(stream.compact(), header.base_id, nullptr, more, fn);
    }
    return scan_nodes_reverse(*stream.external_as<StreamVal>(), end, log, fn,
                              [](const StreamNode&) { return true; });
}

RecordView view_record(const OwnedRecord& record) {
    RecordView view;
    view.id = record.id;
    view.fields.reserve(record.fields.size());
    view.values.reserve(record.values.size());
    for (const std::string& field : record.fields)
        view.fields.emplace_back(field.data(), static_cast<uint32_t>(field.size()));
    for (const std::string& value : record.values)
        view.values.emplace_back(value.data(), static_cast<uint32_t>(value.size()));
    return view;
}

struct IdLess {
    bool operator()(const StreamID& a, const StreamID& b) const { return id_compare(a, b) < 0; }
};

}  // namespace

// The readers of an expanded stream that go on in slices. Each knows how far it is. What leaves the stream
// in front of one of them stays: a node that is trimmed away is handed over as it is (`left`), and an entry
// that is taken out of a node is copied (`removed`, in order). Owner thread only.
struct StreamCursor {
    StreamID at,
        end;  // still to be read, both included; a reversed reader goes down from `end` to `at`
    bool reverse = false;
    bool over = false;
    bool failed = false;  // an entry that it needs could not be kept
    std::map<StreamID, std::shared_ptr<const OwnedRecord>, IdLess> removed;
};
struct StreamPins {
    StreamVal* value = nullptr;
    std::unique_ptr<StreamVal> own;  // the entries of a value that is gone
    std::vector<StreamCursor*> readers;
    // Nodes leave a stream at its front, so in the order of the IDs all of these stand before the value's.
    StreamVal left;

    // The IDs from the first to the last that a reader still comes to.
    struct Span {
        StreamID low{UINT64_MAX, UINT64_MAX}, high{};
    };
    Span span() const {
        Span all;
        for (const StreamCursor* reader : readers) {
            if (reader->over) continue;
            if (id_compare(reader->at, all.low) < 0) all.low = reader->at;
            if (id_compare(reader->end, all.high) > 0) all.high = reader->end;
        }
        return all;
    }
    void take(std::unique_ptr<StreamNode> node) noexcept {
        try {
            if (left.index.full()) {
                auto bigger = left.index.grown();
                left.index.adopt(bigger);
            }
            const StreamID base = node->base_id;
            left.nodes.append(std::move(node), [](size_t) { return true; });
            left.index.push_back(base);
        } catch (const std::bad_alloc&) {
            for (StreamCursor* reader : readers) reader->failed = true;
        }
    }
    // The nodes in `left` that nobody comes to any more go back. A reader leaves them behind one after the
    // other, so that a stream that is trimmed all the time beside readers piles nothing up.
    void let_go() {
        if (left.nodes.empty()) return;
        const Span need = span();
        while (!left.nodes.empty() && id_compare(left.nodes.front().last_id, need.low) < 0) {
            left.nodes.pop_front();
            left.index.pop_front(1);
        }
        while (!left.nodes.empty() && id_compare(left.nodes.back().base_id, need.high) > 0) {
            left.nodes.pop_back();
            left.index.erase(left.index.size() - 1);
        }
    }
};

namespace {

// A writer is about to remove this entry.
void stream_keep(StreamVal& value, const RecordView& record) noexcept {
    std::shared_ptr<OwnedRecord> copy;
    for (StreamCursor* reader : value.pins->readers) {
        if (reader->over || id_compare(record.id, reader->at) < 0 ||
            id_compare(record.id, reader->end) > 0)
            continue;
        try {
            if (!copy) {
                auto fresh = std::make_shared<OwnedRecord>();
                if (!own_record(record, *fresh)) throw std::bad_alloc();
                copy = std::move(fresh);
            }
            reader->removed.emplace(record.id, copy);
        } catch (...) {
            reader->failed = true;
        }
    }
}
// The first nodes leave. For a paused reader they change hands, so trimming costs the same beside one.
void stream_drop_heads(StreamVal& value, size_t count) {
    const auto need = value.pins ? value.pins->span() : StreamPins::Span{};
    for (size_t i = 0; i < count; ++i) {
        auto node = value.nodes.take_front();
        if (__builtin_expect(value.pins != nullptr, false) &&
            id_compare(node->last_id, need.low) >= 0 && id_compare(node->base_id, need.high) <= 0)
            value.pins->take(std::move(node));
    }
    value.index.pop_front(count);
}
// A writer is about to take everything in front of `first` out of the first node (all if that is zero).
void stream_keep_before(StreamVal& value, const StreamID& first) noexcept {
    if (__builtin_expect(value.pins == nullptr, true)) return;
    bool ok = false;
    try {
        ok = scan_nodes_from(
            value, value.pins->span().low,
            [&](const RecordView& record) {
                if (!id_zero(first) && id_compare(record.id, first) >= 0) return false;
                if (!(record.flags & kDeleted)) stream_keep(value, record);
                return true;
            },
            [](const StreamNode&) { return true; });
    } catch (...) {
    }
    if (!ok)
        for (StreamCursor* reader : value.pins->readers) reader->failed = true;
}

// One paused reader: the entries of the stream at its start, whatever is removed or appended meanwhile.
class StreamRead {
    StreamPins* pins_;
    StreamCursor cursor_;
    BackwardLog log_;

public:
    // Entries that come later have higher IDs than the last one now, and those that left before this reader
    // came have lower ones than the first node now: the range ends there.
    StreamRead(StreamVal& value, StreamID start, StreamID end, bool reverse) {
        cursor_.at = start;
        cursor_.end = id_compare(end, value.header.last_id) > 0 ? value.header.last_id : end;
        if (!value.nodes.empty() && id_compare(value.nodes.front().base_id, start) > 0)
            cursor_.at = value.nodes.front().base_id;
        cursor_.reverse = reverse;
        cursor_.over = value.nodes.empty() || id_compare(cursor_.at, cursor_.end) > 0;
        std::unique_ptr<StreamPins> fresh;
        if (!value.pins) {
            fresh = std::make_unique<StreamPins>();
            fresh->value = &value;
        }
        pins_ = fresh ? fresh.get() : value.pins;
        pins_->readers.push_back(&cursor_);
        if (fresh) value.pins = fresh.release();
    }
    StreamRead(const StreamRead&) = delete;
    ~StreamRead() {
        std::erase(pins_->readers, &cursor_);
        if (!pins_->readers.empty()) {
            pins_->let_go();
            return;
        }
        pins_->value->pins = nullptr;
        delete pins_;
    }
    bool more() const { return !cursor_.over; }

    // About `limit` entries more, those that have left included in their place; answers how many it looked
    // at. It stops behind a node: to begin in the middle of one means to decode it from its start again.
    template <class Fn>
    uint64_t next(uint64_t limit, Fn&& fn) {
        if (cursor_.failed) throw std::bad_alloc();
        const bool reverse = cursor_.reverse;
        uint64_t seen = 0;
        enum {
            Going,
            Behind,
            Full,
            Enough
        } state = Going;  // behind the range; the slice; fn has all it wants
        const auto resume = [&](const StreamID& id) {
            (reverse ? cursor_.end : cursor_.at) = id;
            state = Full;
        };
        // The entries that were taken out on this side of the next one. False: nothing more in this slice.
        const auto removed = [&](const StreamID* until) {
            while (!cursor_.removed.empty()) {
                const auto it =
                    reverse ? std::prev(cursor_.removed.end()) : cursor_.removed.begin();
                if (until && (reverse ? id_compare(it->first, *until) < 0
                                      : id_compare(it->first, *until) > 0))
                    break;
                if (seen >= limit) return resume(it->first), false;
                const bool more = fn(view_record(*it->second));
                cursor_.removed.erase(it);
                ++seen;
                if (!more) return state = Enough, false;
            }
            return true;
        };
        // The ID of a record is read word by word: decode_record has just written it so, and a copy of the
        // whole would have to wait for both writes (27 cycles an entry). Where to go on, the node tells.
        const auto visit = [&](const RecordView& record) {
            const bool low = id_compare(record.id, cursor_.at) < 0;
            if (low || id_compare(record.id, cursor_.end) > 0) {
                if (low != reverse) return true;  // not there yet
                state = Behind;
                return false;
            }
            if (__builtin_expect(!cursor_.removed.empty(), false) && !removed(&record.id))
                return false;
            ++seen;
            if ((record.flags & kDeleted) || fn(record)) return true;
            state = Enough;
            return false;
        };
        const auto after = [&](const StreamNode& node) {
            if (seen < limit) return true;
            StreamID on = reverse ? node.base_id : node.last_id;
            if (reverse ? id_decrement(on) : id_increment(on))
                resume(on);
            else
                state = Behind;
            return false;
        };
        const auto scan = [&](StreamVal& part) {
            return reverse ? scan_nodes_reverse(part, cursor_.end, log_, visit, after)
                           : scan_nodes_from(part, cursor_.at, visit, after);
        };
        if (!scan(reverse ? *pins_->value : pins_->left) ||
            (state == Going && !scan(reverse ? pins_->left : *pins_->value)))
            throw std::bad_alloc();
        if ((state == Going || state == Behind) && removed(nullptr)) state = Enough;
        cursor_.over = state == Enough || id_compare(cursor_.at, cursor_.end) > 0;
        pins_->let_go();
        return seen;
    }
};

uint64_t stream_live_length(KvObj* object) {
    CollectionRef stream(object);
    if (stream.encoding() != CollectionEncoding::Compact)
        return stream.external_as<StreamVal>()->entries();
    uint64_t live = 0;
    if (!scan_object(object, [&](const RecordView& record) {
            live += (record.flags & kDeleted) == 0;
            return true;
        }))
        return 0;
    return live;
}

bool first_live_id(KvObj* object, StreamID& id) {
    bool found = false;
    if (!scan_object(object, [&](const RecordView& record) {
            if (!(record.flags & kDeleted)) {
                id = record.id;
                found = true;
                return false;
            }
            return true;
        }))
        return false;
    if (!found) id = {};
    return true;
}

bool last_live_id(const KvObj* object, StreamID& id) {
    if (!object || static_cast<Type>(object->type) != Type::Stream) return false;
    if (object->encoding() == Enc::Compact) {
        const auto* meta = embedded_compact(object);
        id = {meta->aux0(), meta->aux1()};
    } else {
        id = static_cast<const StreamVal*>(object->external_ptr())->last_live;
    }
    return true;
}

void set_last_live(CollectionRef stream, StreamID id) {
    if (stream.is_embedded()) {
        stream.set_aux0(id.ms);
        stream.set_aux1(id.seq);
    } else {
        stream.external_as<StreamVal>()->last_live = id;
    }
}

bool refresh_last_live(CollectionRef stream, StreamID base) {
    StreamID last{};
    auto tail = [&](CompactView log, StreamID previous) {
        RecordView record;
        for (uint32_t i = 1; i < log.size(); ++i) {
            Compact::Entry raw;
            uint32_t pos = 0;
            if (!log.at(i, raw) || !decode_prefix(raw.value, previous, record, pos)) return false;
            if (!(record.flags & kDeleted)) last = record.id;
            previous = record.id;
        }
        return true;
    };
    if (stream.encoding() == CollectionEncoding::Compact) {
        if (!tail(stream.compact(), base)) return false;
    } else {
        // Normal deletion drops empty nodes. Restore can also supply a suffix
        // of tombstone-only nodes, which have no surviving ID to contribute.
        auto& nodes = stream.external_as<StreamVal>()->nodes;
        for (size_t n = nodes.size(); n && id_zero(last); --n) {
            auto& node = nodes[n - 1];
            if (node.physical_entries != node.deleted_entries &&
                !tail(CompactView(&node.log), node.base_id))
                return false;
        }
    }
    set_last_live(stream, last);
    return true;
}

uint64_t tail_field_bytes(const StreamVal& value) {
    uint64_t bytes = good_size(value.head_fields.capacity() * sizeof(std::string)) +
                     good_size(value.tail_fields.capacity() * sizeof(std::string));
    for (const std::string& field : value.head_fields) bytes += string_heap_bytes(field);
    for (const std::string& field : value.tail_fields) bytes += string_heap_bytes(field);
    return bytes;
}

uint64_t measure_node_allocation(const StreamVal& value) {
    uint64_t bytes = value.nodes.allocation_bytes() +
                     good_size(value.index.capacity() * sizeof(StreamNodeIndex)) +
                     tail_field_bytes(value);
    for (size_t i = 0; i < value.nodes.size(); ++i) bytes += value.nodes[i].log.capacity_bytes();
    return bytes;
}

void refresh_allocation(StreamVal& value) {
    value.node_allocation_bytes = measure_node_allocation(value);
    value.note_expanded_allocation(value.node_allocation_bytes);
}

bool write_node_header(StreamNode& node, const StreamHeader& outer) {
    StreamHeader local = outer;
    local.base_id = node.base_id;
    local.last_id = node.last_id;
    local.entries_added = node.physical_entries;
    Compact::Entry entry;
    if (!node.log.at(0, entry)) return false;
    const auto bytes = header_bytes(local);
    return node.log.replace(entry, Slice(bytes.data(), static_cast<uint32_t>(bytes.size())));
}

struct StreamAppend {
    FlatStore& store;
    KvObj* object;
    size_t released = 0;
    size_t acquired = 0;
    bool refused = false;
    static size_t fields(const std::vector<std::string>& names) {
        size_t bytes = good_size(names.capacity() * sizeof(std::string));
        for (const auto& s : names) bytes += string_heap_bytes(s);
        return bytes;
    }
    bool admit(const StreamVal& value, const std::vector<std::string>& names, uint64_t before,
               uint64_t after) {
        if (!object || !store.maxmemory_enabled()) return true;
        refused =
            !store.admit_collection_resize(object, released + before + fields(value.tail_fields),
                                           acquired + after + fields(names));
        return !refused;
    }
};

bool start_node(StreamVal& value, const OwnedRecord& record, StreamAppend* plan = nullptr) {
    StreamNode node;
    node.base_id = node.last_id = record.id;
    node.physical_entries = 1;
    node.deleted_entries = record.deleted;
    node.wire_bytes = 7 + 2 + 2 + stream_lp_integer_bytes(record.fields.size()) + 2 + 2 + 2 + 2 +
                      stream_lp_integer_bytes(record.fields.size() + 3);
    for (const std::string& field : record.fields)
        node.wire_bytes += stream_lp_string_bytes(Slice(field.data(), field.size()));
    for (const std::string& item : record.values)
        node.wire_bytes += stream_lp_string_bytes(Slice(item.data(), item.size()));
    StreamHeader local = value.header;
    local.base_id = local.last_id = record.id;
    local.entries_added = 1;
    const auto hdr = header_bytes(local);
    std::string encoded;
    if (!node.log.append(Slice(hdr.data(), hdr.size())) ||
        !encode_owned_record(record, record.id, {}, true, encoded) ||
        !node.log.append(Slice(encoded.data(), encoded.size())))
        return false;
    try {
        auto fields = record.fields;
        std::vector<StreamNodeIndex> bigger;
        uint64_t extra = node.log.capacity_bytes();
        if (value.index.full()) {
            bigger = value.index.grown();
            extra += good_size(bigger.capacity() * sizeof(StreamNodeIndex)) -
                     good_size(value.index.capacity() * sizeof(StreamNodeIndex));
        }
        if (!value.nodes.append(std::make_unique<StreamNode>(std::move(node)), [&](size_t delta) {
                return !plan || plan->admit(value, fields, 0, extra + delta);
            }))
            return false;
        if (bigger.capacity()) value.index.adopt(bigger);
        value.index.push_back(record.id);
        value.tail_fields.swap(fields);
    } catch (const std::bad_alloc&) {
        return false;
    }
    return true;
}

bool append_owned_external(StreamVal& value, const OwnedRecord& record,
                           const StreamLimits& limits) {
    if (value.nodes.empty()) return start_node(value, record);
    StreamNode& tail = value.nodes.back();
    std::string encoded;
    if (!encode_owned_record(record, tail.last_id, value.tail_fields, false, encoded)) return false;
    uint64_t incoming = 0;
    for (const std::string& field : record.fields) incoming += field.size();
    for (const std::string& item : record.values) incoming += item.size();
    if (stream_node_full(tail, incoming, limits)) return start_node(value, record);
    Compact::Entry first;
    RecordView master;
    if (!tail.log.at(1, first) || !decode_record(first.value, tail.base_id, {}, master))
        return false;
    const uint64_t extra = stream_lp_entry_bytes(
        record.id, master.id, master.fields, record.fields.size(),
        [&](size_t i) { return Slice(record.fields[i].data(), record.fields[i].size()); },
        [&](size_t i) { return Slice(record.values[i].data(), record.values[i].size()); });
    if (!tail.log.append(Slice(encoded.data(), encoded.size()))) return false;
    const uint64_t before =
        record.deleted ? tail.deleted_entries : tail.physical_entries - tail.deleted_entries;
    tail.wire_bytes +=
        extra + stream_lp_integer_bytes(before + 1) - stream_lp_integer_bytes(before);
    tail.last_id = record.id;
    tail.physical_entries++;
    tail.deleted_entries += record.deleted;
    value.tail_fields = record.fields;
    return write_node_header(tail, value.header);
}

bool build_external(StreamVal& destination, const StreamHeader& header,
                    const std::vector<OwnedRecord>& records, const StreamLimits& limits) {
    destination.header = header;
    destination.last_live = {};
    uint32_t live = 0;
    uint64_t payload = 0;
    for (const OwnedRecord& record : records) {
        if (!append_owned_external(destination, record, limits)) return false;
        if (!record.deleted) {
            ++live;
            destination.last_live = record.id;
        }
        for (const std::string& field : record.fields) payload += field.size();
        for (const std::string& value : record.values) payload += value.size();
    }
    destination.first_id = {};
    for (const OwnedRecord& record : records)
        if (!record.deleted) {
            destination.first_id = record.id;
            break;
        }
    destination.node_allocation_bytes = measure_node_allocation(destination);
    destination.promote(CollectionEncoding::Deque, destination.node_allocation_bytes, live,
                        payload);
    return true;
}

template <bool kNotify>
bool externalize_stream(Shard& shard, Op& op, KvObj*& object, bool stage = false) {
    CollectionRef source(object);
    if (!source.is_embedded()) return true;
    StreamHeader header;
    std::vector<OwnedRecord> records;
    if (!compact_header(source.compact(), header) ||
        !collect_compact(source.compact(), header.base_id, records)) {
        reply_err(op.sink(), "ERR out of memory");
        return false;
    }
    auto value = std::make_unique<StreamVal>();
    // Embedded storage is one existing macro node. A CONFIG change affects the
    // next append, not the boundaries of records that are already present.
    if (!value || !build_external(*value, header, records, StreamLimits{0, 0})) {
        reply_err(op.sink(), "ERR out of memory");
        return false;
    }
    KvObj* replacement =
        kvobj_new_stream(object->key(), value.get(), shard.store().deadline(op.hash, object),
                         object->has_ttl_slot());
    if (!replacement) {
        reply_err(op.sink(), "ERR out of memory");
        return false;
    }
    replacement->set_eviction_meta(shard.store().eviction_score(object));
    value.release();
    if (stage) {
        object = replacement;
        return true;
    }
    const FlatStore::InsertResult inserted = shard.store_insert<kNotify>(op.hash, replacement);
    if (inserted != FlatStore::InsertResult::Inserted) {
        kvobj_free(replacement);
        if (inserted == FlatStore::InsertResult::MaxmemoryOom)
            reply_maxmemory_oom(op);
        else
            reply_err(op.sink(), "ERR keyspace insert failed");
        return false;
    }
    object = replacement;
    return true;
}

bool append_op_external(StreamVal& value, const StreamID& id, Op& op, uint32_t first_field,
                        const StreamLimits& limits, StreamAppend& plan) {
    if (value.nodes.empty()) {
        OwnedRecord owned;
        owned.id = id;
        const uint32_t nfields = (op.argc() - first_field) / 2;
        try {
            for (uint32_t i = 0; i < nfields; i++) {
                const Slice f = op.arg(first_field + i * 2);
                const Slice v = op.arg(first_field + i * 2 + 1);
                owned.fields.emplace_back(f.p, f.n);
                owned.values.emplace_back(v.p, v.n);
            }
        } catch (const std::bad_alloc&) {
            return false;
        }
        return start_node(value, owned, &plan);
    }
    StreamNode& tail = value.nodes.back();
    std::string encoded;
    if (!encode_record_from_op(id, tail.last_id, op, first_field, value.tail_fields, false,
                               encoded))
        return false;
    if (stream_node_full(tail, stream_append_raw_bytes(op, first_field), limits)) {
        OwnedRecord owned;
        owned.id = id;
        const uint32_t nfields = (op.argc() - first_field) / 2;
        try {
            for (uint32_t i = 0; i < nfields; i++) {
                const Slice f = op.arg(first_field + i * 2);
                const Slice v = op.arg(first_field + i * 2 + 1);
                owned.fields.emplace_back(f.p, f.n);
                owned.values.emplace_back(v.p, v.n);
            }
        } catch (const std::bad_alloc&) {
            return false;
        }
        return start_node(value, owned, &plan);
    }
    Compact::Entry first;
    RecordView master;
    if (!tail.log.at(1, first) || !decode_record(first.value, tail.base_id, {}, master))
        return false;
    const uint64_t extra = stream_lp_entry_bytes(
        id, master.id, master.fields, (op.argc() - first_field) / 2,
        [&](size_t i) { return op.arg(first_field + i * 2); },
        [&](size_t i) { return op.arg(first_field + i * 2 + 1); });
    // An offset-vector failure can follow a successful log buffer
    // expansion. Keep both capacities, the dictionary and metadata private.
    std::vector<std::string> fields;
    fields.reserve((op.argc() - first_field) / 2);
    for (uint32_t i = first_field; i < op.argc(); i += 2)
        fields.emplace_back(op.arg(i).p, op.arg(i).n);
    StreamNode next = tail;
    if (!next.log.append(Slice(encoded))) return false;
    const uint64_t live = next.physical_entries - next.deleted_entries;
    next.wire_bytes += extra + stream_lp_integer_bytes(live + 1) - stream_lp_integer_bytes(live);
    next.last_id = id;
    next.physical_entries++;
    if (!write_node_header(next, value.header)) return false;
    if (!plan.admit(value, fields, tail.log.capacity_bytes(), next.log.capacity_bytes()))
        return false;
    tail = std::move(next);
    value.tail_fields.swap(fields);
    return true;
}

enum class AddIdKind : uint8_t { Auto, MillisAuto, Explicit };
struct AddId {
    AddIdKind kind = AddIdKind::Explicit;
    StreamID id{};
};

bool resolve_add_id(Shard& shard, const StreamHeader& header, const AddId& requested,
                    StreamID& result, Op& op) {
    if (header.last_id.ms == UINT64_MAX && header.last_id.seq == UINT64_MAX) {
        reply_err(op.sink(),
                  "ERR The stream has exhausted the last possible ID, unable to add more items");
        return false;
    }
    if (requested.kind == AddIdKind::Auto) {
        const uint64_t now = shard.now_ms() < 0 ? 0 : static_cast<uint64_t>(shard.now_ms());
        if (now > header.last_id.ms)
            result = {now, 0};
        else {
            result = header.last_id;
            if (!id_increment(result)) return false;
        }
        if (id_zero(result)) result.seq = 1;
        return true;
    }
    if (requested.kind == AddIdKind::MillisAuto) {
        result.ms = requested.id.ms;
        if (result.ms < header.last_id.ms) {
            reply_err(
                op.sink(),
                "ERR The ID specified in XADD is equal or smaller than the target stream top item");
            return false;
        }
        if (result.ms == header.last_id.ms) {
            if (header.last_id.seq == UINT64_MAX) {
                reply_err(
                    op.sink(),
                    "ERR The ID specified in XADD is equal or smaller than the target stream top item");
                return false;
            }
            result.seq = header.last_id.seq + 1;
        } else
            result.seq = result.ms == 0 ? 1 : 0;
        return true;
    }
    result = requested.id;
    if (id_zero(result)) {
        reply_err(op.sink(), "ERR The ID specified in XADD must be greater than 0-0");
        return false;
    }
    if (id_compare(result, header.last_id) <= 0) {
        reply_err(
            op.sink(),
            "ERR The ID specified in XADD is equal or smaller than the target stream top item");
        return false;
    }
    return true;
}

enum class TrimKind : uint8_t { None, MaxLen, MinId };
struct TrimSpec {
    TrimKind kind = TrimKind::None;
    uint64_t maxlen = 0;
    StreamID minid{};
    bool approximate = false;
    bool limit_given = false;
    uint64_t limit = 0;
};

bool rebuild_compact(Compact& compact, StreamHeader header,
                     const std::vector<OwnedRecord>& records) {
    Compact replacement;
    if (!records.empty())
        header.base_id = records.front().id;
    else
        header.base_id = {};
    const auto hdr = header_bytes(header);
    if (!replacement.append(Slice(hdr.data(), hdr.size()))) return false;
    StreamID previous = header.base_id;
    std::vector<std::string> fields;
    for (size_t i = 0; i < records.size(); i++) {
        std::string encoded;
        if (!encode_owned_record(records[i], previous, fields, i == 0, encoded) ||
            !replacement.append(Slice(encoded.data(), encoded.size())))
            return false;
        previous = records[i].id;
        fields = records[i].fields;
    }
    compact = std::move(replacement);
    return true;
}

struct TrimCut {
    size_t physical = 0;
    uint64_t live = 0;
};

TrimCut trim_cut(const std::vector<OwnedRecord>& records, const TrimSpec& trim, uint64_t live) {
    if (records.empty() || (trim.kind == TrimKind::MaxLen && live <= trim.maxlen)) return {};
    uint64_t node_live = 0;
    for (const OwnedRecord& record : records) node_live += !record.deleted;
    // LIMIT counts surviving entries, not tombstones, and never splits a macro node.
    if (trim.limit && node_live > trim.limit) return {};
    const bool whole = trim.kind == TrimKind::MaxLen
                           ? live - node_live >= trim.maxlen
                           : id_compare(records.back().id, trim.minid) < 0;
    if (whole) return {records.size(), node_live};
    if (trim.approximate) return {};

    TrimCut cut;
    while (cut.physical < records.size()) {
        const OwnedRecord& record = records[cut.physical];
        if (trim.kind == TrimKind::MaxLen ? live - cut.live <= trim.maxlen
                                          : id_compare(record.id, trim.minid) >= 0)
            break;
        cut.live += !record.deleted;
        cut.physical++;
    }
    return cut;
}

// What trim_cut decides about a node as a whole, from the node's own counters and last ID: nothing
// of it goes, all of it goes, or the cut falls inside it. Only an exact trim cuts inside, and only
// that needs the records. An XADD with MAXLEN ~ or MINID ~ on a stream at its cap asks this on
// every call, and the answer is "nothing" for all but one call in a node's worth of them.
enum class NodeCut : uint8_t { None, Whole, Inside };
NodeCut node_cut(const StreamNode& node, const TrimSpec& trim, uint64_t live) {
    if (!node.physical_entries || (trim.kind == TrimKind::MaxLen && live <= trim.maxlen))
        return NodeCut::None;
    const uint64_t node_live = node.physical_entries - node.deleted_entries;
    // LIMIT counts surviving entries, not tombstones, and never splits a macro node.
    if (trim.limit && node_live > trim.limit) return NodeCut::None;
    const bool whole = trim.kind == TrimKind::MaxLen ? live - node_live >= trim.maxlen
                                                     : id_compare(node.last_id, trim.minid) < 0;
    if (whole) return NodeCut::Whole;
    return trim.approximate ? NodeCut::None : NodeCut::Inside;
}

void apply_trim_cut(std::vector<OwnedRecord>& records, const TrimCut& cut) {
    if (cut.physical == records.size())
        records.clear();
    else
        for (size_t i = 0; i < cut.physical; i++) records[i].deleted = true;
    // A partial exact trim leaves tombstones in its macro node. Physically dropping the
    // prefix would change the next append's rollover and a later approximate trim's result.
}

// Construct the cut on the old stream. For XADD, live includes the
// proposed record. A cut entirely before the old tail can be combined
// with the independently staged append without copying intervening nodes.
struct StreamCut {
    size_t heads = 0;
    Compact replacement;
    uint64_t partial = 0;
    StreamID first{};
    uint64_t removed = 0;
    size_t released = 0;
    size_t acquired = 0;

    bool before_tail(const StreamVal& value) const {
        return !id_zero(first) && heads + !replacement.empty() < value.nodes.size();
    }

    bool prepare(StreamVal* value, TrimSpec trim, const StreamLimits& limits, uint64_t live) {
        if (trim.approximate && !trim.limit_given)
            trim.limit = limits.node_max_entries
                             ? std::min<uint64_t>(1000000, uint64_t{100} * limits.node_max_entries)
                             : 10000;
        for (size_t i = 0; i < value->nodes.size(); ++i) {
            StreamNode& node = value->nodes[i];
            const std::vector<std::string>* fields =
                i || value->head_fields.empty() ? nullptr : &value->head_fields;
            NodeCut verdict = NodeCut::None;
            TrimSpec remaining = trim;
            if (i == heads && (!trim.limit || removed < trim.limit)) {
                if (trim.limit) remaining.limit -= removed;
                verdict = node_cut(node, remaining, live - removed);
            }
            if (verdict == NodeCut::Whole) {
                removed += node.physical_entries - node.deleted_entries;
                ++heads;
                continue;
            }
            if (verdict == NodeCut::Inside) {
                // The one node an exact trim reads: the cut is placed record by record.
                StreamHeader local;
                std::vector<OwnedRecord> records;
                if (!compact_header(CompactView(&node.log), local) ||
                    !collect_compact(CompactView(&node.log), node.base_id, records, fields))
                    return false;
                const TrimCut cut = trim_cut(records, remaining, live - removed);
                removed += cut.live;
                if (cut.physical && cut.physical == records.size()) {
                    ++heads;
                    continue;
                }
                if (cut.physical) {
                    apply_trim_cut(records, cut);
                    if (!rebuild_compact(replacement, local, records)) return false;
                    partial = cut.live;
                }
                for (const auto& record : records)
                    if (!record.deleted) {
                        first = record.id;
                        break;
                    }
            } else if (!i && !heads) {
                // Nothing is cut: the first entry of the stream stays the first.
                first = value->first_id;
                break;
            } else if (!scan_compact(
                           CompactView(&node.log), node.base_id,
                           [&](const Compact::Entry&, const RecordView& record) {
                               if (record.flags & kDeleted) return true;
                               first = record.id;
                               return false;
                           },
                           fields)) {
                return false;
            }
            if (!id_zero(first)) break;
        }
        if (!heads && replacement.empty()) return true;
        for (size_t i = 0; i < heads; ++i)
            released += good_size(sizeof(StreamNode)) + value->nodes[i].log.capacity_bytes();
        for (const auto& field : value->head_fields) released += string_heap_bytes(field);
        if (!replacement.empty()) {
            released += value->nodes[heads].log.capacity_bytes();
            acquired = replacement.capacity_bytes();
        }
        if (heads == value->nodes.size())
            for (const auto& field : value->tail_fields) released += string_heap_bytes(field);
        return true;
    }

    void apply(StreamVal* value) {
        if (!heads && replacement.empty()) return;
        stream_drop_heads(*value, heads);
        if (!replacement.empty()) {
            stream_keep_before(*value, first);
            StreamNode& node = value->nodes.front();
            node.log = std::move(replacement);
            stream_node_delete_count(node, partial);
        }
        value->node_allocation_bytes = value->node_allocation_bytes - released + acquired;
        value->head_fields.clear();
        if (value->nodes.empty()) value->tail_fields.clear();
        value->note_expanded_delete_many(static_cast<uint32_t>(removed), 0,
                                         value->node_allocation_bytes);
        value->header.base_id = value->nodes.empty() ? StreamID{} : value->nodes.front().base_id;
        value->first_id = first;
        if (!value->entries()) value->last_live = {};
    }
};

bool trim_stream(KvObj* object, TrimSpec trim, const StreamLimits& limits, uint64_t& removed) {
    removed = 0;
    if (trim.kind == TrimKind::None) return true;
    if (trim.approximate && !trim.limit_given)
        trim.limit = limits.node_max_entries
                         ? std::min<uint64_t>(1000000, uint64_t{100} * limits.node_max_entries)
                         : 10000;
    CollectionRef stream(object);
    StreamHeader header;
    if (!object_header(object, header)) return false;
    const uint64_t live = stream_live_length(object);
    if ((trim.kind == TrimKind::MaxLen && live <= trim.maxlen) ||
        (trim.kind == TrimKind::MinId && live == 0))
        return true;

    if (stream.encoding() == CollectionEncoding::Compact) {
        std::vector<OwnedRecord> records;
        if (!collect_compact(stream.compact(), header.base_id, records)) return false;
        const TrimCut cut = trim_cut(records, trim, live);
        if (!cut.physical) return true;
        removed = cut.live;
        apply_trim_cut(records, cut);
        Compact replacement;
        if (!rebuild_compact(replacement, header, records) ||
            !stream.replace_compact(std::move(replacement)))
            return false;
        if (!records.empty())
            header.base_id = records.front().id;
        else
            header.base_id = {};
        if (removed == live) set_last_live(stream, {});
        return update_object_header(object, header);
    }

    StreamVal* value = stream.external_as<StreamVal>();
    StreamCut cut;
    if (!cut.prepare(value, trim, limits, live)) return false;
    removed = cut.removed;
    cut.apply(value);
    return true;
}

// Room for the whole entry is taken once, rather more than it needs: the parts of an entry asked for theirs
// one by one, and that was half of the work of a range. What was written just before in small parts is read
// in the same parts (the slices of the record), and nothing is written aside and copied (the ID): a larger
// read has to wait until all those writes are done.
template <typename Buf>
void reply_record_to(Buf& sink, const RecordView& record) {
    constexpr size_t kHeader = 24,
                     kId = 41;  // a mark, a 64-bit number and the line end; two numbers
    const size_t count = record.fields.size();
    const Slice* const fields = record.fields.data();
    const Slice* const values = record.values.data();
    size_t room = 3 * kHeader + kId + 2;
    for (size_t i = 0; i < count; i++) room += 2 * (kHeader + 2) + fields[i].n + values[i].n;
    char* const start = sink.reserve(room);
    if (!start) [[unlikely]]
        return;
    char* out = put_header(start, '*', 2);
    // Its length stands in front of the ID, with one digit or with two. Which, is seen behind it: an ID that
    // the clock has given always has more than nine characters.
    uint32_t length;
    size_t digits = record.id.ms < 100000000 ? 1 : 2;
    for (;; digits = 3 - digits) {
        char* const text = out + 3 + digits;
        length = u64_to_dec(text, record.id.ms);
        text[length++] = '-';
        length += u64_to_dec(text + length, record.id.seq);
        if ((length < 10) == (digits == 1)) break;
    }
    out = put_header(out, '$', length) + length;
    *out++ = '\r';
    *out++ = '\n';
    out = put_header(out, '*', static_cast<uint64_t>(count) * 2);
    for (size_t i = 0; i < count; i++) {
        out = put_bulk(out, fields[i].p, fields[i].n);
        out = put_bulk(out, values[i].p, values[i].n);
    }
    sink.advance(static_cast<size_t>(out - start));
}

class VectorReplyBuf {
public:
    explicit VectorReplyBuf(std::vector<uint8_t>& bytes) : bytes_(bytes) {}
    char* reserve(size_t n) {
        base_ = bytes_.size();
        bytes_.resize(base_ + n);
        return reinterpret_cast<char*>(bytes_.data() + base_);
    }
    void advance(size_t n) { bytes_.resize(base_ + n); }
    void append(const char* source, size_t n) {
        char* destination = reserve(n);
        if (n) std::memcpy(destination, source, n);
        advance(n);
    }
    void push_back(char value) { append(&value, 1); }

private:
    std::vector<uint8_t>& bytes_;
    size_t base_ = 0;
};

bool emit_range_payload(KvObj* object, StreamID start, StreamID end, uint64_t count, bool reverse,
                        std::vector<uint8_t>& payload) {
    payload.clear();
    // COUNT is a ceiling, even for an empty range. Grow with encoded
    // records and keep the count header inside the same failure boundary.
    uint32_t emitted = 0;
    try {
        payload.resize(sizeof(emitted));
        VectorReplyBuf body(payload);
        if (!reverse) {
            if (!scan_object_from(object, start, [&](const RecordView& record) {
                    if (record.flags & kDeleted) return true;
                    if (id_compare(record.id, start) < 0) return true;
                    if (id_compare(record.id, end) > 0 || (count && emitted >= count)) return false;
                    reply_record_to(body, record);
                    emitted++;
                    return true;
                })) {
                payload.clear();
                return false;
            }
        } else {
            if (!scan_object_reverse(object, end, [&](const RecordView& record) {
                    if ((record.flags & kDeleted) || id_compare(record.id, end) > 0) return true;
                    if (id_compare(record.id, start) < 0 || (count && emitted >= count))
                        return false;
                    reply_record_to(body, record);
                    emitted++;
                    return true;
                })) {
                payload.clear();
                return false;
            }
        }
    } catch (const std::bad_alloc&) {
        payload.clear();
        return false;
    }
    snapshot_put_u32(payload.data(), emitted);
    return true;
}

bool emit_range_reply(Op& op, KvObj* object, StreamID start, StreamID end, uint64_t count,
                      bool reverse) {
    SmallBuf<256> body;
    uint32_t emitted = 0;
    try {
        if (!reverse) {
            if (!scan_object_from(object, start, [&](const RecordView& record) {
                    if (record.flags & kDeleted) return true;
                    if (id_compare(record.id, start) < 0) return true;
                    if (id_compare(record.id, end) > 0 || (count && emitted >= count)) return false;
                    reply_record_to(body, record);
                    emitted++;
                    return true;
                }))
                return false;
        } else {
            if (!scan_object_reverse(object, end, [&](const RecordView& record) {
                    if ((record.flags & kDeleted) || id_compare(record.id, end) > 0) return true;
                    if (id_compare(record.id, start) < 0 || (count && emitted >= count))
                        return false;
                    reply_record_to(body, record);
                    emitted++;
                    return true;
                }))
                return false;
        }
    } catch (const std::bad_alloc&) {
        return false;
    }
    if (body.failed()) return false;
    auto sink = op.sink();
    reply_array_header(sink, emitted);
    sink.append(body.data(), body.size());
    return true;
}

bool reply_range_payload(Op& op, const std::vector<uint8_t>& payload) {
    if (payload.size() < 4) return false;
    auto sink = op.sink();
    reply_array_header(sink, snapshot_get_u32(payload.data()));
    sink.append(reinterpret_cast<const char*>(payload.data() + 4), payload.size() - 4);
    return true;
}

bool parse_range_bound(Op& op, Slice input, bool start, StreamID& id) {
    bool exclusive = input.n && input.p[0] == '(';
    if (exclusive) {
        input.p++;
        input.n--;
    }
    if (!stream_parse_id(input, id, start ? 0 : UINT64_MAX, !exclusive)) {
        reply_invalid_stream_id(op);
        return false;
    }
    if (exclusive && !(start ? id_increment(id) : id_decrement(id))) {
        reply_err(op.sink(), start ? "ERR invalid start ID for the interval"
                                   : "ERR invalid end ID for the interval");
        return false;
    }
    return true;
}

// A range of a large stream, in slices. The header counts the entries, so they are built first.
LongWork long_range(Op& op, std::shared_ptr<StreamRead> read, uint64_t count, slices::Kind kind) {
    // One piece per slice: what is written does not move when more comes.
    std::list<SmallBuf<256>> pieces;
    uint64_t emitted = 0, bytes = 0;
    uint64_t left = co_await kind;
    while (read->more()) {
        auto& piece = pieces.emplace_back();
        piece.expect(bytes / pieces.size());
        const uint64_t n = read->next(left, [&](const RecordView& record) {
            reply_record_to(piece, record);
            return ++emitted != count;  // no COUNT: 0
        });
        if (piece.failed()) throw std::bad_alloc();
        bytes += piece.size();
        left = co_await Units{n};
    }
    read.reset();
    reply_array_header(op.sink(), emitted);
    op.sink().expect(bytes);
    left = co_await slices::sized(slices::ReplyRow, slices::kLine, 1);
    for (; !pieces.empty() && !op.reply.failed(); pieces.pop_front()) {
        const auto& piece = pieces.front();
        append_lines(op, piece.data(), piece.size());
        left = co_await Units{slices::lines(piece.size())};
    }
}
bool range_in_slices(Op& op, KvObj* object, StreamID start, StreamID end, uint64_t count,
                     bool reverse) try {
    const CollectionRef stream(object);
    if (stream.encoding() == CollectionEncoding::Compact) return false;
    // How many entries lie between two IDs is not known without a walk: at most as many as there are.
    const uint64_t most = count ? std::min<uint64_t>(count, stream.entries()) : stream.entries();
    auto& value = *stream.external_as<StreamVal>();
    const auto kind =
        slices::sized(slices::StreamRow, value.node_allocation_bytes, stream.entries());
    if (!collection_yielding(op, kind, most)) return false;
    yield_work(
        op, kind,
        long_range(op, std::make_shared<StreamRead>(value, start, end, reverse), count, kind));
    return true;
} catch (const std::bad_alloc&) {
    return false;
}

template <bool kNotify>
void range_generic(Shard& shard, Op& op, bool reverse) {
    StreamID start, end;
    if (!stream_parse_range_start(op, op.arg(reverse ? 3 : 2), start) ||
        !parse_range_bound(op, op.arg(reverse ? 2 : 3), false, end))
        return;

    uint64_t count = 0;
    for (uint32_t i = 4; i < op.argc(); i += 2) {
        if (!op.arg(i).eq_icase("count") || op.argc() - i < 2) {
            reply_syntax(op.sink());
            return;
        }
        int64_t parsed;
        if (!parse_i64_option(op.arg(i + 1), parsed)) {
            reply_err(op.sink(), "ERR value is not an integer or out of range");
            return;
        }
        count = parsed > 0 ? static_cast<uint64_t>(parsed) : 0;
    }
    KvObj* object = shard.store_find_read<kNotify>(op.hash, op.key());
    if (!object) {
        reply_array_header(op.sink(), 0);
        return;
    }
    if (!obj_type_check(object, Type::Stream, op.sink())) return;
    // Omitted COUNT is unlimited. An explicit nonpositive count gives a null
    // array only after both bounds, the option list and the key have passed.
    if (op.argc() > 4 && !count) {
        reply_null_array(op.sink(), op.resp3());
        return;
    }
    if (range_in_slices(op, object, start, end, count, reverse)) return;
    if (!emit_range_reply(op, object, start, end, count, reverse))
        reply_err(op.sink(), "ERR corrupt stream encoding");
}

struct AddOptions {
    bool nomkstream = false;
    TrimSpec trim;
    uint32_t id_arg = 0;
    AddId id;
};

// The options of XADD and XTRIM, by the rules of Redis (streamParseAddOrTrimArgsOrReply): in any
// order, up to the ID for XADD and to the end for XTRIM. False after an error reply. id_arg is the
// place of the ID, or argc() when the command has none.
bool parse_add_or_trim(Op& op, bool xadd, AddOptions& options) {
    const auto refuse = [&](const char* error) {
        reply_err(op.sink(), error);
        return false;
    };
    TrimSpec& trim = options.trim;
    uint32_t pos = 2;
    for (; pos < op.argc(); ++pos) {
        const Slice option = op.arg(pos);
        const uint32_t more = op.argc() - 1 - pos;
        if (xadd && option.sv() == "*") {
            options.id.kind = AddIdKind::Auto;
            break;
        }
        const bool maxlen = option.eq_icase("maxlen");
        int64_t number = 0;
        if (more && (maxlen || option.eq_icase("minid"))) {
            if (trim.kind != TrimKind::None)
                return refuse(
                    "ERR syntax error, MAXLEN and MINID options at the same time are not "
                    "compatible");
            const Slice mark = op.arg(pos + 1);
            trim.approximate = more >= 2 && mark.sv() == "~";
            pos += trim.approximate || (more >= 2 && mark.sv() == "=") ? 2 : 1;
            if (!maxlen) {
                if (!stream_parse_id(op.arg(pos), trim.minid)) {
                    reply_invalid_stream_id(op);
                    return false;
                }
                trim.kind = TrimKind::MinId;
                continue;
            }
            if (!parse_i64_option(op.arg(pos), number))
                return refuse("ERR value is not an integer or out of range");
            if (number < 0) return refuse("ERR The MAXLEN argument must be >= 0.");
            trim.maxlen = static_cast<uint64_t>(number);
            trim.kind = TrimKind::MaxLen;
        } else if (more && option.eq_icase("limit")) {
            if (!parse_i64_option(op.arg(++pos), number))
                return refuse("ERR value is not an integer or out of range");
            if (number < 0) return refuse("ERR The LIMIT argument must be >= 0.");
            trim.limit = static_cast<uint64_t>(number);
            trim.limit_given = true;
        } else if (xadd && option.eq_icase("nomkstream")) {
            options.nomkstream = true;
        } else if (xadd) {
            bool next_seq = false;
            if (!stream_parse_id(option, options.id.id, 0, false, &next_seq)) {
                reply_invalid_stream_id(op);
                return false;
            }
            options.id.kind = next_seq ? AddIdKind::MillisAuto : AddIdKind::Explicit;
            break;
        } else {
            reply_syntax(op.sink());
            return false;
        }
    }
    options.id_arg = pos;
    if (trim.limit && trim.kind == TrimKind::None)
        return refuse(
            "ERR syntax error, LIMIT cannot be used without specifying a trimming strategy");
    if (!xadd && trim.kind == TrimKind::None)
        return refuse("ERR syntax error, XTRIM must be called with a trimming strategy");
    if (trim.limit_given && !trim.approximate)
        return refuse("ERR syntax error, LIMIT cannot be used without the special ~ option");
    return true;
}

template <bool kNotify>
void cmd_xadd(Shard& shard, Op& op) try {
    AddOptions options;
    if (!parse_add_or_trim(op, true, options)) return;
    const uint32_t first_field = options.id_arg + 1;
    if (op.argc() < first_field + 2 || ((op.argc() - first_field) & 1u)) {
        reply_err(op.sink(), "ERR wrong number of arguments for 'xadd' command");
        return;
    }
    if (options.id.kind == AddIdKind::Explicit && id_zero(options.id.id)) {
        reply_err(op.sink(), "ERR The ID specified in XADD must be greater than 0-0");
        return;
    }
    KvObj* object = shard.store_find<kNotify>(op.hash, op.key());
    if (!obj_type_check(object, Type::Stream, op.sink())) return;
    if (!object && options.nomkstream) {
        reply_null(op.sink(), op.resp3());
        return;
    }

    StreamHeader header;
    if (object && !object_header(object, header)) {
        reply_err(op.sink(), "ERR corrupt stream encoding");
        return;
    }
    StreamID id;
    if (!resolve_add_id(shard, header, options.id, id, op)) return;

    KvObj* original = object;
    std::unique_ptr<KvObj, decltype(&kvobj_free)> candidate(nullptr, kvobj_free);
    StreamCut cut;
    bool planned = false;
    const bool trimming = options.trim.kind != TrimKind::None &&
                          !(options.trim.kind == TrimKind::MaxLen &&
                            (object ? stream_live_length(object) : 0) < options.trim.maxlen);
    if (!object) {
        auto owned = std::make_unique<StreamVal>();
        auto* value = owned.get();
        value->header.base_id = value->header.last_id = id;
        value->header.entries_added = 1;
        value->first_id = value->last_live = id;
        const auto hdr = header_bytes(value->header);
        std::string encoded;
        if (!value->append(Slice(hdr.data(), hdr.size())) ||
            !encode_record_from_op(id, id, op, first_field, {}, true, encoded) ||
            !value->append(Slice(encoded.data(), encoded.size()))) {
            reply_err(op.sink(), "ERR out of memory");
            return;
        }
        // A first entry can itself exceed the embedded ceiling. Do not leave an external KvObj
        // wrapping an ever-growing Compact log: tier 1 is the macro-node representation.
        if (value->compact().encoded_bytes() > kCollectionEmbedMax) {
            std::vector<OwnedRecord> records;
            if (!collect_compact(CompactView(&value->mutable_compact()), value->header.base_id,
                                 records) ||
                !build_external(*value, value->header, records, shard.stream_limits())) {
                reply_err(op.sink(), "ERR out of memory");
                return;
            }
        }
        KvObj* fresh = kvobj_adopt_stream(op.key(), value);
        if (!fresh) {
            reply_err(op.sink(), "ERR out of memory");
            return;
        }
        owned.release();
        candidate.reset(fresh);
        object = fresh;
    } else {
        // An inline trim can still fail after the append. Keep the combined
        // log private until both operations and the quota check succeed.
        // Group/PEL state stays on the live object throughout.
        if (object->encoding() == Enc::Extern) {
            auto& src = *CollectionRef(object).external_as<StreamVal>();
            // An approximate trim is decided by counters, so a stream of one node asks too: it
            // then needs no private copy to learn that nothing is cut. An exact trim of one node
            // cuts inside the tail, which the copy below handles.
            if (trimming &&
                (src.nodes.size() > 1 || (options.trim.approximate && !src.nodes.empty()))) {
                if (!cut.prepare(&src, options.trim, shard.stream_limits(),
                                 stream_live_length(object) + 1))
                    throw std::bad_alloc();
                planned = cut.before_tail(src);
            }
            if ((trimming && !planned) || src.encoding() == CollectionEncoding::Compact) {
                auto copy = std::make_unique<StreamVal>();
                static_cast<CompactValue&>(*copy) = src;
                copy->header = src.header;
                copy->first_id = src.first_id;
                copy->nodes = src.nodes;
                copy->index = src.index;
                copy->head_fields = src.head_fields;
                copy->tail_fields = src.tail_fields;
                refresh_allocation(*copy);
                candidate.reset(kvobj_new_stream(op.key(), copy.get(), object->expire_at_ms(),
                                                 object->has_ttl_slot()));
                if (!candidate) throw std::bad_alloc();
                copy.release();
                object = candidate.get();
            }
        }
        CollectionRef before(object);
        std::vector<std::string> previous_fields;
        StreamID previous = header.base_id;
        if (before.encoding() == CollectionEncoding::Compact) {
            if (!scan_compact(before.compact(), header.base_id,
                              [&](const Compact::Entry&, const RecordView& record) {
                                  previous = record.id;
                                  previous_fields.clear();
                                  for (Slice field : record.fields)
                                      previous_fields.emplace_back(field.p, field.n);
                                  return true;
                              })) {
                reply_err(op.sink(), "ERR corrupt stream encoding");
                return;
            }
            if (before.compact().size() == 1) {
                previous = id;
                header.base_id = id;
            }
            std::string encoded;
            if (!encode_record_from_op(id, previous, op, first_field, previous_fields,
                                       before.compact().size() == 1, encoded)) {
                reply_err(op.sink(), "ERR out of memory");
                return;
            }
            const uint64_t next =
                before.compact().encoded_bytes() + Compact::entry_encoded_size(encoded.size());
            const StreamLimits& limits = shard.stream_limits();
            bool rollover = false;
            if (!stream_node_rollover(before.compact(), header.base_id, nullptr,
                                      stream_append_raw_bytes(op, first_field), limits, rollover)) {
                reply_err(op.sink(), "ERR corrupt stream encoding");
                return;
            }
            if (before.is_embedded() && (rollover || !before.embedded_bytes_fit(next))) {
                if (!externalize_stream<kNotify>(shard, op, object, true)) return;
                candidate.reset(object);
            } else if (before.is_embedded() && trimming) {
                candidate.reset(kvobj_reheader(object, object->expire_at_ms()));
                if (!candidate) throw std::bad_alloc();
                object = candidate.get();
                if (!CollectionRef(object).embedded_bytes_fit(next)) {
                    if (!externalize_stream<kNotify>(shard, op, object, true)) return;
                    candidate.reset(object);
                }
            } else if (!before.is_embedded()) {
                // Old MKSTREAM snapshots carry groups on an external Compact
                // value. Promote in place through a temporary so allocation
                // failure preserves both the log and its group/PEL lifetime.
                std::vector<OwnedRecord> records;
                StreamVal replacement;
                if (!collect_compact(before.compact(), header.base_id, records) ||
                    !build_external(replacement, header, records, limits)) {
                    reply_err(op.sink(), "ERR out of memory");
                    return;
                }
                StreamVal* value = before.external_as<StreamVal>();
                value->nodes.swap(replacement.nodes);
                value->index.swap(replacement.index);
                value->head_fields.swap(replacement.head_fields);
                value->tail_fields.swap(replacement.tail_fields);
                value->first_id = replacement.first_id;
                value->node_allocation_bytes = replacement.node_allocation_bytes;
                value->promote(CollectionEncoding::Deque, value->node_allocation_bytes,
                               replacement.entries(), replacement.payload_bytes());
            }
        }

        CollectionRef stream(object);
        ObjectSizeTracker tracker(shard.store(), candidate ? nullptr : object);
        header.last_id = id;
        header.entries_added++;
        if (stream.encoding() == CollectionEncoding::Compact) {
            std::string encoded;
            if (!encode_record_from_op(id, previous, op, first_field, previous_fields,
                                       stream.compact().size() == 1, encoded) ||
                !stream.append(Slice(encoded.data(), encoded.size())) ||
                !update_object_header(object, header)) {
                reply_err(op.sink(), "ERR out of memory");
                return;
            }
        } else {
            StreamVal* value = stream.external_as<StreamVal>();
            if (value->nodes.empty()) header.base_id = id;
            const size_t old_nodes = value->nodes.size();
            const uint64_t old_tail_capacity =
                value->nodes.empty() ? 0 : value->nodes.back().log.capacity_bytes();
            const uint64_t old_field_bytes = tail_field_bytes(*value);
            const auto directory = [&] {
                return value->nodes.allocation_bytes() +
                       good_size(value->index.capacity() * sizeof(StreamNodeIndex));
            };
            const auto old_directory = directory();
            StreamAppend plan{shard.store(), candidate ? nullptr : object, cut.released,
                              cut.acquired};
            if (!append_op_external(*value, id, op, first_field, shard.stream_limits(), plan)) {
                if (plan.refused)
                    reply_maxmemory_oom(op);
                else
                    reply_err(op.sink(), "ERR out of memory");
                return;
            }
            value->header = header;
            if (value->nodes.size() == old_nodes) {
                value->node_allocation_bytes =
                    value->node_allocation_bytes - old_tail_capacity - old_field_bytes +
                    value->nodes.back().log.capacity_bytes() + tail_field_bytes(*value);
            } else {
                value->node_allocation_bytes += directory() - old_directory +
                                                value->nodes.back().log.capacity_bytes() +
                                                tail_field_bytes(*value) - old_field_bytes;
            }
            value->note_expanded_insert(0, value->node_allocation_bytes);
            if (id_zero(value->first_id)) value->first_id = id;
            if (planned) cut.apply(value);
        }
        set_last_live(stream, id);
    }

    uint64_t trimmed = planned ? cut.removed : 0;
    if (trimming && !planned && !trim_stream(object, options.trim, shard.stream_limits(), trimmed))
        throw std::bad_alloc();
    if (candidate && original && original->encoding() == Enc::Extern) {
        auto& old = *CollectionRef(original).external_as<StreamVal>();
        auto& next = *CollectionRef(object).external_as<StreamVal>();
        if (!shard.store().admit_collection_resize(original, old.allocation_bytes(),
                                                   next.allocation_bytes())) {
            reply_maxmemory_oom(op);
            return;
        }
        ObjectSizeTracker tracker(shard.store(), original);
        // The staged log has lost what was trimmed: readers of the old one keep that. A node that is cut
        // inside is in both of them; nothing but its entries is missing in the new one.
        if (old.pins) {
            size_t heads = 0;
            while (heads < old.nodes.size() &&
                   (next.nodes.empty() ||
                    id_compare(old.nodes[heads].last_id, next.nodes.front().base_id) < 0))
                ++heads;
            stream_drop_heads(old, heads);
            stream_keep_before(old, next.first_id);
        }
        static_cast<CompactValue&>(old) = std::move(static_cast<CompactValue&>(next));
        old.nodes.swap(next.nodes);
        old.index.swap(next.index);
        old.head_fields.swap(next.head_fields);
        old.tail_fields.swap(next.tail_fields);
        old.node_allocation_bytes = next.node_allocation_bytes;
        old.first_id = next.first_id;
        old.last_live = next.last_live;
        old.header = next.header;
    } else if (candidate) {
        if (original) object->set_eviction_meta(original->eviction_meta());
        const auto result = shard.store_insert<kNotify>(op.hash, object);
        if (result != FlatStore::InsertResult::Inserted) {
            if (result == FlatStore::InsertResult::MaxmemoryOom)
                reply_maxmemory_oom(op);
            else
                reply_err(op.sink(), "ERR keyspace insert failed");
            return;
        }
        candidate.release();
    }
    if constexpr (kNotify) {
        notify_record(shard, op, NOTIFY_STREAM, NotifyEventId::Xadd, op.key());
        if (trimmed) notify_record(shard, op, NOTIFY_STREAM, NotifyEventId::Xtrim, op.key());
    }
    reply_id(op, id);
    // XREAD registers the captured physical namespace, which SWAPDB may remap.
    if (shard.has_blocking_waiters())
        blocking_publish_key(shard, op.hash, op.key().p, op.key().n,
                             kSingleDatabase ? 0 : op.physical_db);
} catch (const std::bad_alloc&) {
    reply_err(op.sink(), "ERR out of memory");
}

template <bool kNotify>
void cmd_xlen(Shard& shard, Op& op) {
    KvObj* object = shard.store_find_read<kNotify>(op.hash, op.key());
    if (!obj_type_check(object, Type::Stream, op.sink())) return;
    reply_int(op.sink(), object ? static_cast<long long>(stream_live_length(object)) : 0);
}

template <bool kNotify>
void cmd_xrange(Shard& shard, Op& op) {
    range_generic<kNotify>(shard, op, false);
}
template <bool kNotify>
void cmd_xrevrange(Shard& shard, Op& op) {
    range_generic<kNotify>(shard, op, true);
}

bool delete_one(KvObj* object, const StreamID& wanted) {
    CollectionRef stream(object);
    if (stream.encoding() == CollectionEncoding::Compact) {
        StreamHeader header;
        if (!compact_header(stream.compact(), header)) return false;
        bool deleted = false;
        std::vector<Slice> previous_fields;
        StreamID previous = header.base_id;
        for (uint32_t i = 1; i < stream.compact().size(); i++) {
            Compact::Entry raw;
            RecordView record;
            if (!stream.compact().at(i, raw) ||
                !decode_record(raw.value, previous, previous_fields, record))
                return false;
            if (id_equal(record.id, wanted)) {
                if (record.flags & kDeleted) return false;
                if (stream_live_length(object) == 1) {
                    Compact empty;
                    return rebuild_compact(empty, header, {}) &&
                           stream.replace_compact(std::move(empty));
                }
                std::string replacement(raw.value.p, raw.value.n);
                replacement[record.flags_offset] = static_cast<char>(record.flags | kDeleted);
                deleted = stream.replace(raw, Slice(replacement.data(), replacement.size()));
                return deleted;
            }
            if (id_compare(record.id, wanted) > 0) return false;
            previous = record.id;
            previous_fields = record.fields;
        }
        return false;
    }
    StreamVal* value = stream.external_as<StreamVal>();
    if (value->index.empty()) return false;
    const size_t at = value->index.after(wanted);
    if (!at) return false;
    const uint32_t node_index = static_cast<uint32_t>(at - 1);
    StreamNode& node = value->nodes[node_index];
    std::vector<Slice> previous_fields;
    if (node_index == 0 && !value->head_fields.empty()) {
        try {
            previous_fields.reserve(value->head_fields.size());
            for (const std::string& field : value->head_fields)
                previous_fields.emplace_back(field.data(), static_cast<uint32_t>(field.size()));
        } catch (const std::bad_alloc&) {
            return false;
        }
    }
    StreamID previous = node.base_id;
    for (uint32_t i = 1; i < node.log.size(); i++) {
        Compact::Entry raw;
        RecordView record;
        if (!node.log.at(i, raw) || !decode_record(raw.value, previous, previous_fields, record))
            return false;
        if (id_equal(record.id, wanted)) {
            if (record.flags & kDeleted) return false;
            const bool remove_node = node.deleted_entries + 1 == node.physical_entries;
            const bool tail_removed = remove_node && node_index + 1 == value->nodes.size();
            std::vector<std::string> new_tail_fields;
            // Prepare the surviving tail dictionary before mutating the log. Redis drops a
            // completely deleted node; retaining it changes later append/trim boundaries.
            if (tail_removed && node_index) {
                StreamNode& tail = value->nodes[node_index - 1];
                try {
                    if (!scan_compact(
                            CompactView(&tail.log), tail.base_id,
                            [&](const Compact::Entry&, const RecordView& entry) {
                                new_tail_fields.clear();
                                for (Slice field : entry.fields)
                                    new_tail_fields.emplace_back(field.p, field.n);
                                return true;
                            },
                            node_index == 1 && !value->head_fields.empty() ? &value->head_fields
                                                                           : nullptr))
                        return false;
                } catch (const std::bad_alloc&) {
                    return false;
                }
            }
            if (__builtin_expect(value->pins != nullptr, false)) stream_keep(*value, record);
            std::string replacement(raw.value.p, raw.value.n);
            replacement[record.flags_offset] = static_cast<char>(record.flags | kDeleted);
            if (!node.log.replace(raw, Slice(replacement.data(), replacement.size()))) return false;
            stream_node_delete_count(node, 1);
            value->note_expanded_delete(0, value->node_allocation_bytes);
            if (remove_node) {
                value->nodes.erase(node_index);
                value->index.erase(node_index);
                if (!node_index) value->head_fields.clear();
                if (tail_removed) value->tail_fields.swap(new_tail_fields);
                refresh_allocation(*value);
            }
            return true;
        }
        if (id_compare(record.id, wanted) > 0) return false;
        previous = record.id;
        previous_fields = record.fields;
    }
    return false;
}

template <bool kNotify>
void cmd_xdel(Shard& shard, Op& op) {
    std::vector<StreamID> ids;
    try {
        ids.resize(op.argc() - 2);
    } catch (const std::bad_alloc&) {
        reply_err(op.sink(), "ERR out of memory");
        return;
    }
    // The key comes first, as in Redis: a missing one answers 0 and the IDs are not looked at.
    KvObj* object = shard.store_find<kNotify>(op.hash, op.key());
    if (!object) {
        reply_int(op.sink(), 0);
        return;
    }
    if (!obj_type_check(object, Type::Stream, op.sink())) return;
    for (uint32_t i = 2; i < op.argc(); i++)
        if (!stream_parse_id(op.arg(i), ids[i - 2])) {
            reply_invalid_stream_id(op);
            return;
        }
    ObjectSizeTracker tracker(shard.store(), object);
    StreamHeader header;
    if (!object_header(object, header)) {
        reply_err(op.sink(), "ERR corrupt stream encoding");
        return;
    }
    StreamID last{};
    last_live_id(object, last);
    bool lost_tail = false;
    uint64_t removed = 0;
    for (const StreamID& id : ids)
        if (delete_one(object, id)) {
            lost_tail |= id_equal(id, last);
            removed++;
            if (id_compare(id, header.max_deleted_entry_id) > 0) header.max_deleted_entry_id = id;
        }
    if (removed) {
        CollectionRef current(object);
        if (current.encoding() == CollectionEncoding::Compact) {
            if (current.compact().size() == 1) header.base_id = {};
        } else {
            const auto& nodes = current.external_as<StreamVal>()->nodes;
            header.base_id = nodes.empty() ? StreamID{} : nodes[0].base_id;
        }
        if ((lost_tail && !refresh_last_live(current, header.base_id)) ||
            !update_object_header(object, header)) {
            reply_err(op.sink(), "ERR corrupt stream encoding");
            return;
        }
        CollectionRef stream(object);
        if (stream.encoding() != CollectionEncoding::Compact)
            first_live_id(object, stream.external_as<StreamVal>()->first_id);
        if constexpr (kNotify)
            notify_record(shard, op, NOTIFY_STREAM, NotifyEventId::Xdel, op.key());
    }
    reply_int(op.sink(), static_cast<long long>(removed));
}

template <bool kNotify>
void cmd_xtrim(Shard& shard, Op& op) try {
    AddOptions options;
    if (!parse_add_or_trim(op, false, options)) return;
    KvObj* object = shard.store_find<kNotify>(op.hash, op.key());
    if (!object) {
        reply_int(op.sink(), 0);
        return;
    }
    if (!obj_type_check(object, Type::Stream, op.sink())) return;
    ObjectSizeTracker tracker(shard.store(), object);
    uint64_t removed = 0;
    if (!trim_stream(object, options.trim, shard.stream_limits(), removed)) {
        reply_err(op.sink(), "ERR out of memory");
        return;
    }
    if constexpr (kNotify)
        if (removed) notify_record(shard, op, NOTIFY_STREAM, NotifyEventId::Xtrim, op.key());
    reply_int(op.sink(), static_cast<long long>(removed));
} catch (const std::bad_alloc&) {
    reply_err(op.sink(), "ERR out of memory");
}

#define TOMO_HANDLER_PAIR(fn) fn<false>, 1, 1, 1, notify_handler<fn<true>>

static const CommandSpec /* TOMO_TOOL_BIND kTable */ kTable[] = {
    {"XADD", 5, -1, CmdFlags::Write | CmdFlags::DenyOom, TOMO_HANDLER_PAIR(cmd_xadd)},
    {"XLEN", 2, 2, CmdFlags::Readonly, TOMO_HANDLER_PAIR(cmd_xlen)},
    {"XRANGE", 4, -1, CmdFlags::Readonly | CmdFlags::Pausable, TOMO_HANDLER_PAIR(cmd_xrange)},
    {"XREVRANGE", 4, -1, CmdFlags::Readonly | CmdFlags::Pausable, TOMO_HANDLER_PAIR(cmd_xrevrange)},
    {"XDEL", 3, -1, CmdFlags::Write, TOMO_HANDLER_PAIR(cmd_xdel)},
    {"XTRIM", 4, -1, CmdFlags::Write, TOMO_HANDLER_PAIR(cmd_xtrim)},
    {"XREAD", 4, -1,
     CmdFlags::Readonly | CmdFlags::CursorShard | CmdFlags::Blocking | CmdFlags::MultiShard |
         CmdFlags::StreamRoute,
     cmd_xshard_only, 0, 0, 0},
};

#undef TOMO_HANDLER_PAIR

}  // namespace

void stream_pins_keep(StreamVal& value) {
    auto& pins = *value.pins;
    try {
        pins.own = std::make_unique<StreamVal>();
        pins.own->nodes.swap(value.nodes);
        pins.own->index.swap(value.index);
        pins.own->head_fields.swap(value.head_fields);
        pins.own->pins = &pins;
        pins.value = pins.own.get();
    } catch (...) {
        static StreamVal nothing;  // never written: the readers fail before they look at it
        pins.value = &nothing;
        for (StreamCursor* reader : pins.readers) reader->failed = true;
    }
    value.pins = nullptr;
}

bool stream_object_header(KvObj* object, StreamHeader& header) {
    return object_header(object, header);
}

bool stream_object_update_header(KvObj* object, const StreamHeader& header) {
    return update_object_header(object, header);
}

uint64_t stream_object_live_length(KvObj* object) { return stream_live_length(object); }

uint64_t stream_object_physical_length(KvObj* object) {
    uint64_t count = 0;
    if (!object || !scan_object(object, [&](const RecordView&) {
            count++;
            return true;
        }))
        return 0;
    return count;
}

bool stream_object_first_live(KvObj* object, StreamID& id) { return first_live_id(object, id); }

bool stream_object_last_live(KvObj* object, StreamID& id) { return last_live_id(object, id); }

bool stream_object_collect(KvObj* object, const StreamID& start, bool exclusive, uint64_t count,
                           bool include_deleted, std::vector<StreamOwnedEntry>& entries) {
    entries.clear();
    bool oom = false;
    const bool ok = scan_object_from(object, start, [&](const RecordView& record) {
        const int order = id_compare(record.id, start);
        if (order < 0 || (exclusive && order == 0)) return true;
        if (!include_deleted && (record.flags & kDeleted)) return true;
        if (count && entries.size() >= count) return false;
        try {
            StreamOwnedEntry entry;
            entry.id = record.id;
            entry.deleted = (record.flags & kDeleted) != 0;
            entry.fields.reserve(record.fields.size());
            entry.values.reserve(record.values.size());
            for (Slice field : record.fields) entry.fields.emplace_back(field.p, field.n);
            for (Slice value : record.values) entry.values.emplace_back(value.p, value.n);
            entries.push_back(std::move(entry));
        } catch (const std::bad_alloc&) {
            oom = true;
            return false;
        }
        return true;
    });
    return ok && !oom;
}

bool stream_object_find(KvObj* object, const StreamID& id, StreamOwnedEntry& entry, bool& found) {
    found = false;
    std::vector<StreamOwnedEntry> records;
    if (!stream_object_collect(object, id, false, 1, true, records)) return false;
    if (!records.empty() && id_equal(records.front().id, id)) {
        entry = std::move(records.front());
        found = true;
    }
    return true;
}

bool stream_object_merge_scan(KvObj* object, void* context, StreamMergeNext next,
                              StreamMergeVisit visit) {
    if (!object) return false;
    StreamID target;
    bool have_target = next(context, target);
    if (!have_target) return true;

    auto advance_target = [&](const RecordView* record) {
        if (record) {
            StreamBorrowedEntry entry;
            entry.id = record->id;
            entry.deleted = (record->flags & kDeleted) != 0;
            entry.fields = &record->fields;
            entry.values = &record->values;
            visit(context, target, &entry);
        } else {
            visit(context, target, nullptr);
        }
        have_target = next(context, target);
    };
    auto merge_record = [&](const RecordView& record) {
        while (have_target && id_compare(target, record.id) < 0) advance_target(nullptr);
        if (!have_target) return false;
        if (id_equal(target, record.id)) advance_target(&record);
        return have_target;
    };

    CollectionRef stream(object);
    if (stream.encoding() == CollectionEncoding::Compact) {
        StreamHeader header;
        if (!compact_header(stream.compact(), header) ||
            !scan_compact(stream.compact(), header.base_id,
                          [&](const Compact::Entry&, const RecordView& record) {
                              return merge_record(record);
                          }))
            return false;
    } else {
        StreamVal* value = stream.external_as<StreamVal>();
        if (value->index.empty()) {
            if (!value->nodes.empty()) return false;
        } else {
            const size_t position = value->index.after(target);
            uint32_t node_index = position ? static_cast<uint32_t>(position - 1) : 0;
            while (have_target && node_index < value->nodes.size()) {
                StreamNode& node = value->nodes[node_index];
                if (id_compare(target, node.last_id) > 0) {
                    // The next node that can hold the target; never the same node again.
                    const size_t found = value->index.after(target, node_index + 1);
                    node_index = std::max(static_cast<uint32_t>(found - 1), node_index + 1);
                    continue;
                }
                if (!scan_compact(
                        CompactView(&node.log), node.base_id,
                        [&](const Compact::Entry&, const RecordView& record) {
                            return merge_record(record) && id_compare(target, node.last_id) <= 0;
                        },
                        node_index == 0 && !value->head_fields.empty() ? &value->head_fields
                                                                       : nullptr))
                    return false;
                node_index++;
            }
        }
    }
    while (have_target) advance_target(nullptr);
    return true;
}

bool stream_force_external(Shard& shard, Op& op, KvObj*& object, bool notify) {
    return notify ? externalize_stream<true>(shard, op, object)
                  : externalize_stream<false>(shard, op, object);
}

bool stream_create_empty_external(Shard& shard, Op& op, bool notify, KvObj*& object) {
    object = nullptr;
    auto* value = new (std::nothrow) StreamVal;
    if (!value) {
        reply_err(op.sink(), "ERR out of memory");
        return false;
    }
    // An empty macro-node stream has no nodes, but already uses the same append
    // path as an XADD-created stream after promotion. Groups remain cold state.
    if (!build_external(*value, value->header, {}, shard.stream_limits())) {
        delete value;
        reply_err(op.sink(), "ERR out of memory");
        return false;
    }
    KvObj* fresh = kvobj_new_stream(op.arg(2), value);
    if (!fresh) {
        delete value;
        reply_err(op.sink(), "ERR out of memory");
        return false;
    }
    const FlatStore::InsertResult inserted = notify ? shard.store_insert<true>(op.hash, fresh)
                                                    : shard.store_insert<false>(op.hash, fresh);
    if (inserted != FlatStore::InsertResult::Inserted) {
        kvobj_free(fresh);
        if (inserted == FlatStore::InsertResult::MaxmemoryOom)
            reply_maxmemory_oom(op);
        else
            reply_err(op.sink(), "ERR keyspace insert failed");
        return false;
    }
    object = fresh;
    return true;
}

bool stream_parse_id(Slice input, StreamID& id, uint64_t missing_seq, bool ends, bool* next_seq) {
    // Redis reads a C string. So does this, which cuts an ID at a zero byte as Redis does.
    char text[128];
    if (input.n >= sizeof(text)) return false;
    std::memcpy(text, input.p, input.n);
    text[input.n] = '\0';
    const auto number = [](const char* digits, uint64_t& value) {
        int64_t canonical = 0;
        if (parse_i64_option(Slice(digits, static_cast<uint32_t>(std::strlen(digits))),
                             canonical)) {
            value = static_cast<uint64_t>(canonical);
            return canonical >= 0;
        }
        char* end = nullptr;
        errno = 0;
        value = std::strtoull(digits, &end, 10);
        return !errno && end != digits && !*end;
    };
    if ((text[0] == '-' || text[0] == '+') && !text[1]) {
        if (ends) id = text[0] == '-' ? StreamID{} : StreamID{UINT64_MAX, UINT64_MAX};
        return ends;
    }
    char* const dash = std::strchr(text, '-');
    if (dash) *dash = '\0';
    StreamID parsed{0, missing_seq};
    if (!number(text, parsed.ms)) return false;
    if (dash && next_seq && dash[1] == '*' && !dash[2]) {
        *next_seq = true;
        parsed.seq = 0;
    } else if (dash && !number(dash + 1, parsed.seq)) {
        return false;
    }
    id = parsed;
    return true;
}

bool stream_parse_range_start(Op& op, Slice input, StreamID& id) {
    return parse_range_bound(op, input, true, id);
}

bool stream_parse_range_end(Op& op, Slice input, StreamID& id) {
    return parse_range_bound(op, input, false, id);
}

bool stream_parse_xread_id(Slice input, StreamID& id, bool& latest) {
    latest = input.n == 1 && (input.p[0] == '$' || input.p[0] == '+');
    if (latest) {
        // Only a symbolic ID sets latest: an explicit maximal numeric ID stays literal.
        id = input.p[0] == '+' ? StreamID{UINT64_MAX, UINT64_MAX} : StreamID{};
        return true;
    }
    return stream_parse_id(input, id);
}

namespace {

// Walk option operands in the same order for dispatch, metadata, and execution.
// Routing only needs positions. It must skip binary group/consumer names even if
// they spell STREAMS or BLOCK, without reporting errors or sampling the clock.
struct ReadOptions {
    uint32_t first_key = 0;
    uint32_t group = 0;
    uint64_t count = 0;
    int64_t deadline_ms = 0;
    bool block = false;
    bool noack = false;
};

template <bool validate>
const char* read_options(const Op& op, uint32_t command, bool grouped, ReadOptions& out) {
    for (uint32_t i = command + 1; i < op.argc();) {
        const Slice word = op.arg(i++);
        if (word.eq_icase("streams") && i < op.argc()) {
            out.first_key = i;
            return nullptr;
        }
        if (word.eq_icase("group") && op.argc() - i >= 2) {
            if (!grouped)
                return "ERR The GROUP option is only supported by XREADGROUP. You called XREAD instead.";
            out.group = i;
            i += 2;
        } else if (word.eq_icase("noack")) {
            if (!grouped)
                return "ERR The NOACK option is only supported by XREADGROUP. You called XREAD instead.";
            out.noack = true;
        } else if (word.eq_icase("count") && i < op.argc()) {
            if constexpr (validate) {
                int64_t n;
                if (!parse_i64_option(op.arg(i), n))
                    return "ERR value is not an integer or out of range";
                out.count = n > 0 ? static_cast<uint64_t>(n) : 0;
            }
            ++i;
        } else if (word.eq_icase("block") && i < op.argc()) {
            out.block = true;
            if constexpr (validate) {
                // Every BLOCK must be legal, even if another follows or EXEC
                // suppresses the wait. Only the final deadline is installed.
                int64_t ms;
                if (!parse_i64_option(op.arg(i), ms))
                    return "ERR timeout is not an integer or out of range";
                if (ms < 0) return "ERR timeout is negative";
                const int64_t now = ms ? now_realtime_ms() : 0;
                if (now > INT64_MAX - ms) return "ERR timeout is out of range";
                out.deadline_ms = now + ms;
            }
            ++i;
        } else {
            return "ERR syntax error";
        }
    }
    return "ERR syntax error";
}

}  // namespace

uint32_t stream_xreadgroup_first_key(const Op& op, uint32_t command) {
    ReadOptions options;
    read_options<false>(op, command, true, options);
    return options.first_key;
}

bool stream_xread_has_block_option(const Op& op) {
    const bool grouped = op.cmd_name().eq_icase("xreadgroup");
    if (!grouped && !op.cmd_name().eq_icase("xread")) return false;
    ReadOptions options;
    if (read_options<false>(op, 0, grouped, options) || !options.block) return false;
    // Only a new-entry read can wait. Historical delivery stays with the owner.
    return !grouped ||
           (op.argc() - options.first_key == 2 && op.arg(options.first_key + 1).sv() == ">");
}

bool stream_parse_xread(Op& op, StreamXreadArgs& parsed) {
    parsed = {};
    ReadOptions options;
    if (const char* error = read_options<true>(op, 0, false, options)) {
        reply_err(op.sink(), error);
        return false;
    }
    parsed.block = options.block;
    parsed.deadline_ms = options.deadline_ms;
    parsed.count = options.count;
    parsed.first_key = options.first_key;
    const uint32_t remaining = op.argc() - parsed.first_key;
    if (remaining & 1u) {
        reply_err(op.sink(),
                  "ERR Unbalanced 'xread' list of streams: for each stream key an ID, "
                  "'+', or '$' must be specified.");
        return false;
    }
    parsed.key_count = remaining / 2;
    parsed.first_id = parsed.first_key + parsed.key_count;
    for (uint32_t i = 0; i < parsed.key_count; i++) {
        const Slice word = op.arg(parsed.first_id + i);
        if (word.sv() == ">") {
            reply_err(op.sink(),
                      "ERR The > ID can be specified only when calling XREADGROUP "
                      "using the GROUP <group> <consumer> option.");
            return false;
        }
        StreamID id;
        bool latest;
        if (!stream_parse_xread_id(word, id, latest)) {
            reply_invalid_stream_id(op);
            return false;
        }
    }
    return true;
}

bool stream_parse_xreadgroup(Op& op, StreamXreadGroupArgs& parsed) {
    parsed = {};
    ReadOptions options;
    if (const char* error = read_options<true>(op, 0, true, options)) {
        reply_err(op.sink(), error);
        return false;
    }
    // The group waiter and delivery path support one stream. Redis, which takes several, answers
    // with this error for an odd number of arguments, and then asks for the group.
    const uint32_t streams = op.argc() - options.first_key;
    if (streams != 2 && (options.group || streams % 2)) {
        reply_err(op.sink(),
                  "ERR Unbalanced 'xreadgroup' list of streams: for each stream key "
                  "an ID or '>' must be specified.");
        return false;
    }
    if (!options.group) {
        reply_err(op.sink(), "ERR Missing GROUP option for XREADGROUP");
        return false;
    }
    parsed.group_arg = options.group;
    parsed.consumer_arg = options.group + 1;
    parsed.key_arg = options.first_key;
    parsed.id_arg = options.first_key + 1;
    parsed.noack = options.noack;
    parsed.count = options.count;
    parsed.block = options.block;
    parsed.deadline_ms = options.deadline_ms;
    const Slice cursor = op.arg(parsed.id_arg);
    // `>` is the largest ID in Redis, and the largest ID written out is `>`. Whether the text is
    // an ID at all is for the owner to say, after it has looked for the key and the group.
    StreamID id;
    parsed.new_entries = cursor.sv() == ">" || (stream_parse_id(cursor, id) &&
                                                id.ms == UINT64_MAX && id.seq == UINT64_MAX);
    return true;
}

bool stream_object_last_id(const KvObj* object, StreamID& id) {
    if (!object || static_cast<Type>(object->type) != Type::Stream) return false;
    if (static_cast<Enc>(object->enc) == Enc::Compact) {
        StreamHeader header;
        if (!compact_header(CollectionRef(const_cast<KvObj*>(object)).compact(), header))
            return false;
        id = header.last_id;
        return true;
    }
    id = static_cast<const StreamVal*>(object->external_ptr())->header.last_id;
    return true;
}

bool stream_resolve_xread_id(const KvObj* object, StreamID& cursor) {
    if (cursor.ms != UINT64_MAX || cursor.seq != UINT64_MAX)
        return stream_object_last_id(object, cursor);  // $
    // + starts immediately before the last surviving entry, including when XDEL removed
    // the generated last ID. An empty stream resolves to 0-0 before it registers a waiter.
    if (!last_live_id(object, cursor)) return false;
    if (!id_zero(cursor)) id_decrement(cursor);
    return true;
}

bool stream_object_has_live_after(const KvObj* object, const StreamID& cursor) {
    if (!object || static_cast<Type>(object->type) != Type::Stream) return false;
    StreamID last;
    if (!last_live_id(object, last) || id_zero(last)) return false;
    return id_compare(last, cursor) > 0;
}

StreamReadResult stream_xread_gather(Shard& shard, Slice key, uint64_t hash, const StreamID& cursor,
                                     bool latest, uint64_t count, std::vector<uint8_t>& payload,
                                     const StreamID* upper_bound) {
    return stream_xread_collect(shard.notify_carrier() ? shard.store_find_read<true>(hash, key)
                                                       : shard.store_find_read<false>(hash, key),
                                cursor, latest, count, payload, upper_bound);
}

StreamReadResult stream_xread_collect(KvObj* object, const StreamID& cursor, bool latest,
                                      uint64_t count, std::vector<uint8_t>& payload,
                                      const StreamID* upper_bound) {
    if (!object) {
        payload.clear();
        return StreamReadResult::Missing;
    }
    if (static_cast<Type>(object->type) != Type::Stream) return StreamReadResult::WrongType;
    StreamID start = cursor;
    if (latest) {
        if (!stream_resolve_xread_id(object, start)) return StreamReadResult::Corrupt;
    }
    if (!id_increment(start)) {
        payload.clear();
        return StreamReadResult::Empty;
    }
    const StreamID end = upper_bound ? *upper_bound : StreamID{UINT64_MAX, UINT64_MAX};
    if (!emit_range_payload(object, start, end, count, false, payload))
        return StreamReadResult::Oom;
    return payload.size() >= 4 && snapshot_get_u32(payload.data()) ? StreamReadResult::Ready
                                                                   : StreamReadResult::Empty;
}

bool stream_reply_xread_payload(Op& op, Slice key, const std::vector<uint8_t>& payload) {
    // RESP3 models XREAD's outer result as key => entries, so the caller emits a map and this
    // helper must not wrap each map entry in the RESP2 two-element pair array.
    if (!op.resp3()) reply_array_header(op.sink(), 2);
    reply_bulk(op.sink(), key);
    return reply_range_payload(op, payload);
}

namespace {

// Snapshot format v2: the v1 record sequence followed by the cold consumer-group blob. Load keeps
// accepting v1. Group serialization lives in t_stream_groups.cc so ordinary streams do not pull
// map machinery into this translation unit.
// The owner write gate keeps the source stable through the last byte of this
// record. Hold slices into it, never a copy of a field's payload. A partial
// head trim can leave the first record referring to the old field dictionary.
struct StreamSave final : SnapshotSaveCursor::State {
    uint32_t node = 0, index = 0, logical = 0;
    StreamID previous{};
    std::vector<Slice> fields;
    RecordView record;
    bool ready = false;
    size_t part = 0;  // fixed prefix, then one field/value pair per part

    bool advance(const CollectionRef& stream) {
        auto* value = stream.encoding() == CollectionEncoding::Compact
                          ? nullptr
                          : stream.external_as<StreamVal>();
        while (node < (value ? value->nodes.size() : 1)) {
            const auto pack = value ? CompactView(&value->nodes[node].log) : stream.compact();
            Compact::Entry raw;
            if (!index) {
                if (!pack.first(raw)) return false;
                logical = raw.span;
                index = 1;
                fields.clear();
                if (value) {
                    previous = value->nodes[node].base_id;
                    if (!node)
                        for (const auto& field : value->head_fields) fields.emplace_back(field);
                } else {
                    StreamHeader header;
                    if (!compact_header(pack, header)) return false;
                    previous = header.base_id;
                }
            }
            if (index == pack.size()) {
                ++node;
                index = 0;
                continue;
            }
            if (!pack.at_known_offset(logical, index, raw) ||
                !decode_record(raw.value, previous, fields, record))
                return false;
            logical += raw.span;
            ++index;
            previous = record.id;
            fields.swap(record.fields);
            ready = true;
            part = 0;
            return true;
        }
        return false;
    }

    bool emit(SnapshotElementEmitter& e) {
        if (!part) {
            const uint8_t deleted = (record.flags & kDeleted) != 0;
            if (!e.put_u64(record.id.ms) || !e.put_u64(record.id.seq) || !e.put(&deleted, 1) ||
                !e.put_u32(fields.size()))
                return false;
            ++part;
            e.next(0);
        }
        while (part <= fields.size()) {
            const auto field = fields[part - 1], value = record.values[part - 1];
            if (!e.put_u32(field.n) || !e.put(field.p, field.n) || !e.put_u32(value.n) ||
                !e.put(value.p, value.n))
                return false;
            ++part;
            e.next(0);
        }
        ready = false;
        return true;
    }
};

SnapshotHookStatus stream_snapshot_begin(const KvObj& object, SnapshotSaveCursor& cursor,
                                         uint8_t& encoding) try {
    if (static_cast<Type>(object.type) != Type::Stream) return SnapshotHookStatus::Corrupt;
    cursor = {};
    cursor.object = &object;
    const CollectionRef stream(const_cast<KvObj*>(&object));
    encoding = stream.encoding() == CollectionEncoding::Compact ? 1 : 2;
    const auto* value = stream.is_embedded() ? nullptr : stream.external_as<StreamVal>();
    cursor.node = value ? value->groups : nullptr;
    cursor.total = 64 + stream_groups_snapshot_size(cursor.node);
    // Count physical records, including tombstones. Reuse the same sequential
    // decoder for sizing and output, even for an unindexed compact pack.
    if (encoding == 1) {
        if (stream.compact().empty()) return SnapshotHookStatus::Corrupt;
        cursor.index = stream.compact().size() - 1;
    } else {
        for (size_t i = 0; i < value->nodes.size(); ++i) {
            const auto& node = value->nodes[i];
            if (node.log.empty() || node.log.size() - 1 > UINT32_MAX - cursor.index)
                return SnapshotHookStatus::Corrupt;
            cursor.index += node.log.size() - 1;
        }
    }
    StreamSave size;
    for (uint32_t i = 0; i < cursor.index; ++i) {
        if (!size.advance(stream)) return SnapshotHookStatus::Corrupt;
        cursor.total += 21;
        for (size_t j = 0; j < size.fields.size(); ++j)
            cursor.total += 8ull + size.fields[j].n + size.record.values[j].n;
    }
    if (cursor.index) cursor.state = std::make_unique<StreamSave>();
    return SnapshotHookStatus::Ok;
} catch (const std::bad_alloc&) {
    return SnapshotHookStatus::Oom;
}

SnapshotHookStatus stream_snapshot_read(SnapshotSaveCursor& cursor, uint8_t* destination,
                                        size_t capacity, size_t& written) try {
    written = 0;
    if (!cursor.object) return SnapshotHookStatus::Corrupt;
    auto* object = const_cast<KvObj*>(cursor.object);
    SnapshotElementEmitter e{destination, capacity};
    e.next(cursor.resume);
    if (cursor.offset < 64) {
        StreamHeader header;
        if (!object_header(object, header)) return SnapshotHookStatus::Corrupt;
        const auto bytes = header_bytes(header);
        if (!e.put_u32(2) || !e.put(bytes.data(), bytes.size()) || !e.put_u32(cursor.index))
            return e.finish(cursor, written);
        e.next(0);
    }
    while (cursor.index && e.out < capacity) {
        auto& pos = static_cast<StreamSave&>(*cursor.state);
        if (!pos.ready && !pos.advance(CollectionRef(object))) return SnapshotHookStatus::Corrupt;
        if (!pos.emit(e)) return e.finish(cursor, written);
        if (!--cursor.index) cursor.state.reset();  // switch to the cold group iterator
    }
    if (e.out < capacity && cursor.offset + e.out < cursor.total &&
        !stream_groups_snapshot_emit(cursor.node, cursor, e))
        return SnapshotHookStatus::Corrupt;
    return e.finish(cursor, written);
} catch (const std::bad_alloc&) {
    return SnapshotHookStatus::Oom;
}

SnapshotHookStatus stream_snapshot_load(Slice key, uint8_t encoding, int64_t expire_at_ms,
                                        Slice payload, const TypeLimits&, int64_t,
                                        KvObj*& result) {
    result = nullptr;
    if ((encoding != 1 && encoding != 2) || payload.n < 64) return SnapshotHookStatus::Corrupt;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(payload.p);
    size_t left = payload.n;
    const uint32_t version = snapshot_get_u32(p);
    if (version != 1 && version != 2) return SnapshotHookStatus::Corrupt;
    StreamHeader header;
    header.base_id = {snapshot_get_u64(p + 4), snapshot_get_u64(p + 12)};
    header.last_id = {snapshot_get_u64(p + 20), snapshot_get_u64(p + 28)};
    header.max_deleted_entry_id = {snapshot_get_u64(p + 36), snapshot_get_u64(p + 44)};
    header.entries_added = snapshot_get_u64(p + 52);
    const uint32_t count = snapshot_get_u32(p + 60);
    p += 64;
    left -= 64;
    std::vector<OwnedRecord> records;
    try {
        records.reserve(count);
    } catch (const std::bad_alloc&) {
        return SnapshotHookStatus::Oom;
    }
    for (uint32_t n = 0; n < count; n++) {
        if (left < 21) return SnapshotHookStatus::Corrupt;
        OwnedRecord record;
        record.id = {snapshot_get_u64(p), snapshot_get_u64(p + 8)};
        record.deleted = p[16] != 0;
        const uint32_t fields = snapshot_get_u32(p + 17);
        p += 21;
        left -= 21;
        try {
            record.fields.reserve(fields);
            record.values.reserve(fields);
            for (uint32_t i = 0; i < fields; i++) {
                if (left < 4) return SnapshotHookStatus::Corrupt;
                uint32_t len = snapshot_get_u32(p);
                p += 4;
                left -= 4;
                if (left < len) return SnapshotHookStatus::Corrupt;
                record.fields.emplace_back(reinterpret_cast<const char*>(p), len);
                p += len;
                left -= len;
                if (left < 4) return SnapshotHookStatus::Corrupt;
                len = snapshot_get_u32(p);
                p += 4;
                left -= 4;
                if (left < len) return SnapshotHookStatus::Corrupt;
                record.values.emplace_back(reinterpret_cast<const char*>(p), len);
                p += len;
                left -= len;
            }
            records.push_back(std::move(record));
        } catch (const std::bad_alloc&) {
            return SnapshotHookStatus::Oom;
        }
    }
    if (version == 1 && left) return SnapshotHookStatus::Corrupt;
    auto* value = new (std::nothrow) StreamVal;
    if (!value) return SnapshotHookStatus::Oom;
    value->header = header;
    Compact compact;
    if (!rebuild_compact(compact, header, records)) {
        delete value;
        return SnapshotHookStatus::Oom;
    }
    if (encoding == 1 && compact.encoded_bytes() <= kCollectionEmbedMax) {
        value->replace_compact(std::move(compact));
        for (auto it = records.rbegin(); it != records.rend(); ++it)
            if (!it->deleted) {
                value->last_live = it->id;
                break;
            }
    } else if (!build_external(*value, header, records, StreamLimits{})) {
        delete value;
        return SnapshotHookStatus::Oom;
    }
    if (version == 2 && !stream_groups_snapshot_load(*value, Slice(reinterpret_cast<const char*>(p),
                                                                   static_cast<uint32_t>(left)))) {
        delete value;
        return SnapshotHookStatus::Corrupt;
    }
    result = value->groups ? kvobj_new_stream(key, value, expire_at_ms)
                           : kvobj_adopt_stream(key, value, expire_at_ms);
    if (!result) {
        delete value;
        return SnapshotHookStatus::Oom;
    }
    return SnapshotHookStatus::Ok;
}

}  // namespace

SnapshotTypeHooks stream_snapshot_hooks() {
    return {stream_snapshot_begin, stream_snapshot_read, stream_snapshot_load};
}

CommandTable stream_command_table() { return {kTable, sizeof(kTable) / sizeof(kTable[0])}; }

}  // namespace tomo
