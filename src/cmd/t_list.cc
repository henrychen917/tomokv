// t_list.cc — Redis-compatible single-key list commands.
//
// Small lists are one Compact. Expanded lists are a doubly linked list of Compact nodes; all
// ownership remains on the shard executor and no collection storage is borrowed by replies.
#include "../base/numeric.h"
#include "command.h"
#include "collection_edit.h"
#include "long_reply.h"
#include "blocking.h"
#include "notify.h"
#include "xshard.h"
#include "../core/shard.h"
#include "../exec/op.h"
#include "../net/resp.h"
#include "../snapshot/format.h"
#include "../store/kvobj.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <vector>

namespace tomo {

void reply_maxmemory_oom(Op& op);
namespace {

// list-max-listpack-size defaults to an 8 KiB budget. Keep the existing 16-bit node count
// bound; the shard supplies the configured count and byte limits. An oversized element lives in
// a one-element Compact node, matching quicklist's isolated plain-node policy while retaining this
// tree's one Compact node representation.
constexpr uint32_t kNodeMaxEntries = std::numeric_limits<uint16_t>::max();

void reply_oom(Op& op) { reply_err(op.sink(), "ERR out of memory"); }
void reply_integer_error(Op& op) {
    reply_err(op.sink(), "ERR value is not an integer or out of range");
}
void reply_non_min_i64(Op& op) {
    reply_err(
        op.sink(),
        "ERR value is out of range, value must between -9223372036854775807 and 9223372036854775807");
}

bool parse_i64(Slice s, int64_t& out) { return parse_canonical_i64(s, out); }

CollectionRef list_value(KvObj* object) { return CollectionRef(object); }

// ObjectSizeTracker now lives in flatstore.h (shared by every family).

void clear_nodes(ListVal& list) {
    if (list.pins) list.pins->inherit(list);  // for readers that go on in slices
    ListVal::destroy_chain(list.head);
    list.head = list.tail = nullptr;
    list.node_allocation_bytes = 0;
}

void adopt_nodes(ListVal& dst, ListVal& src) {
    clear_nodes(dst);
    dst.head = src.head;
    dst.tail = src.tail;
    dst.node_allocation_bytes = src.node_allocation_bytes;
    src.head = src.tail = nullptr;
    src.node_allocation_bytes = 0;
    if (dst.pins)
        for (ListNode* node = dst.head; node; node = node->next) dst.born(node);
}

// Redis's hysteresis is based on listpack wire size, not this implementation's ULEB framing or
// allocator capacity. Against a limit that a pack is mostly far from, a bound is enough: Redis frames
// an entry with at most ten bytes (header and back length), ours with at least one.
template <class Packed>
uint64_t redis_listpack_bytes(const Packed& packed, uint64_t extra, uint64_t limit) {
    const uint64_t bound = 7 + packed.encoded_bytes() + 9 * uint64_t{packed.size()};
    return bound + extra <= limit ? bound : packed.listpack_bytes();
}

// Redis's rule for a list that takes `added` more elements of `bytes` together: the listpack as it is
// plus the plain lengths. The framing of the new ones is not in it, nor what they replace.
bool list_takes(const CollectionRef& list, uint32_t added, uint64_t bytes,
                const CompactLimit& limit) {
    return list.encoding() == CollectionEncoding::Compact &&
           list.list_fits(limit, list.entries() + added,
                          redis_listpack_bytes(list.compact(), bytes, limit.max_value) + bytes);
}

void demote_shrunk_list(CollectionRef& list, const CompactLimit& limit) {
    if (list.encoding() != CollectionEncoding::Deque) return;
    ListVal* expanded = list.external_as<ListVal>();
    if (!expanded->head || expanded->head != expanded->tail ||
        list.entries() > limit.max_entries / 2)
        return;
    // Half the bytes, but only where the limit is one of bytes. Where it counts elements
    // (list-max-listpack-size above zero), only an element that stands alone in Redis is too big.
    const Compact& values = expanded->head->values;
    if (limit.max_entries == UINT32_MAX ? values.listpack_bytes() > limit.max_value / 2
                                        : values.payload_bytes() > limit.max_value)
        return;
    // Move the sole node's packed storage; no allocation or copy can fail here.
    expanded->keep(expanded->head);
    Compact packed = std::move(expanded->head->values);
    clear_nodes(*expanded);
    static_cast<CompactValue&>(*expanded) = CompactValue{};
    expanded->replace_compact(std::move(packed));
}

bool node_takes(uint32_t entries, uint64_t bytes, Slice value, const CompactLimit& limit) {
    return value.n <= limit.max_value && entries < std::min(limit.max_entries, kNodeMaxEntries) &&
           bytes + Compact::entry_encoded_size(value.n) <= limit.max_value;
}
bool node_can_insert(const ListNode* node, Slice value, const CompactLimit& limit) {
    return node && node_takes(node->values.size(), node->values.encoded_bytes(), value, limit);
}

bool expanded_push(ListVal& list, Slice value, bool left, const CompactLimit& limit) {
    ListNode* node = left ? list.head : list.tail;
    if (node_can_insert(node, value, limit)) {
        const size_t old_capacity = node->values.capacity_bytes();
        list.keep(node);
        const bool ok = left ? node->values.prepend(value) : node->values.append(value);
        list.node_allocation_bytes += node->values.capacity_bytes() - old_capacity;
        if (list.encoding() == CollectionEncoding::Deque)
            list.note_expanded_allocation(list.node_allocation_bytes);
        if (!ok) return false;
        return true;
    }

    auto* fresh = new (std::nothrow) ListNode;
    if (!fresh) return false;
    if (!fresh->values.append(value)) {
        delete fresh;
        return false;
    }
    if (!list.head) {
        list.head = list.tail = fresh;
    } else if (left) {
        list.keep_links(list.head);
        fresh->next = list.head;
        list.head->prev = fresh;
        list.head = fresh;
    } else {
        list.keep_links(list.tail);
        fresh->prev = list.tail;
        list.tail->next = fresh;
        list.tail = fresh;
    }
    list.born(fresh);
    list.node_allocation_bytes += good_size(sizeof(ListNode)) + fresh->values.capacity_bytes();
    return true;
}

bool expanded_edge(const ListVal& list, bool left, Compact::Entry& out) {
    const ListNode* node = left ? list.head : list.tail;
    return node && (left ? node->values.first(out) : node->values.last(out));
}

bool expanded_pop(ListVal& list, bool left, uint32_t& payload_size) {
    ListNode* node = left ? list.head : list.tail;
    if (!node) return false;
    list.keep(node);
    const bool ok =
        left ? node->values.pop_front(&payload_size) : node->values.pop_back(&payload_size);
    if (!ok) return false;
    if (!node->values.empty()) return true;

    list.keep_links(node->prev);
    list.keep_links(node->next);
    if (node->prev)
        node->prev->next = node->next;
    else
        list.head = node->next;
    if (node->next)
        node->next->prev = node->prev;
    else
        list.tail = node->prev;
    list.node_allocation_bytes -= good_size(sizeof(ListNode)) + node->values.capacity_bytes();
    list.drop(node);
    return true;
}

class ListCursor {
public:
    static ListCursor seek(const CollectionRef& list, uint32_t logical_index) {
        ListCursor cur;
        if (logical_index >= list.entries()) return cur;
        cur.global_ = logical_index;
        if (list.encoding() == CollectionEncoding::Compact) {
            cur.pack_ = list.compact();
            cur.local_ = logical_index;
            cur.valid_ = true;
            return cur;
        }

        const ListVal* expanded = list.external_as<ListVal>();
        cur.list_ = expanded;

        if (logical_index <= list.entries() / 2) {
            uint32_t remaining = logical_index;
            cur.node_ = expanded->head;
            while (cur.node_ && remaining >= cur.node_->values.size()) {
                remaining -= cur.node_->values.size();
                cur.node_ = expanded->next(cur.node_);
            }
            if (cur.node_) {
                cur.pack_ = CompactView(const_cast<Compact*>(&cur.node_->values));
                cur.local_ = remaining;
                cur.valid_ = true;
            }
        } else {
            uint32_t remaining = list.entries() - logical_index - 1;
            cur.node_ = expanded->tail;
            while (cur.node_ && remaining >= cur.node_->values.size()) {
                remaining -= cur.node_->values.size();
                cur.node_ = expanded->prev(cur.node_);
            }
            if (cur.node_) {
                cur.pack_ = CompactView(const_cast<Compact*>(&cur.node_->values));
                cur.local_ = cur.node_->values.size() - remaining - 1;
                cur.valid_ = true;
            }
        }
        return cur;
    }

    static ListCursor edge(const CollectionRef& list, bool reverse) {
        ListCursor cur = seek(list, reverse ? list.entries() - 1 : 0);
        cur.reverse_ = reverse;
        return cur;
    }

    bool valid() const { return valid_; }
    uint32_t position() const { return global_; }
    uint32_t local() const { return local_; }
    ListNode* node() const { return const_cast<ListNode*>(node_); }
    bool get(Compact::Entry& out) const { return valid_ && pack_.at(local_, out); }

    void next() {
        if (!valid_) return;
        if (!reverse_) {
            global_++;
            if (local_ + 1 < pack_.size()) {
                local_++;
                return;
            }
            if (!node_) {
                valid_ = false;
                return;
            }
            node_ = list_->next(node_);
            if (!node_) {
                valid_ = false;
                return;
            }
            pack_ = CompactView(const_cast<Compact*>(&node_->values));
            local_ = 0;
        } else {
            if (global_) global_--;
            if (local_) {
                local_--;
                return;
            }
            if (!node_) {
                valid_ = false;
                return;
            }
            node_ = list_->prev(node_);
            if (!node_) {
                valid_ = false;
                return;
            }
            pack_ = CompactView(const_cast<Compact*>(&node_->values));
            local_ = pack_.size() - 1;
        }
    }

private:
    const ListVal* list_ = nullptr;
    const ListNode* node_ = nullptr;
    CompactView pack_;
    uint32_t local_ = 0;
    uint32_t global_ = 0;
    bool reverse_ = false;
    bool valid_ = false;
};

uint64_t node_bytes(const ListNode& node) {
    return good_size(sizeof(ListNode)) + node.values.capacity_bytes();
}
// Copies nodes of a list, from `node` up to `end`, behind those that `out` has.
void copy_nodes(const ListVal& list, const ListNode* node, const ListNode* end, ListVal& out) {
    for (; node != end; node = list.next(node)) {
        auto fresh = std::make_unique<ListNode>();
        fresh->values = node->values;
        fresh->prev = out.tail;
        out.node_allocation_bytes += node_bytes(*fresh);
        (out.tail ? out.tail->next : out.head) = fresh.get();
        out.tail = fresh.release();
    }
}

// The ordinary owner never pays to copy a list after the old version
// retires. With two live snapshots, detach before changing any link.
bool list_writable(Shard& shard, KvObj* object) try {
    if (!object || object->encoding() != Enc::Extern) return true;
    auto& list = *CollectionRef(object).external_as<ListVal>();
    if (!list.chain) return true;
    if (!list.take_chain()) {
        ListVal copy;
        copy_nodes(list, list.head, nullptr, copy);
        if (list.pins) list.pins->inherit(list);  // for readers that go on in slices
        list.leave_chain();
        adopt_nodes(list, copy);
    }
    list.note_expanded_allocation(list.node_allocation_bytes);
    shard.store().recharge(object);
    return true;
} catch (const std::bad_alloc&) {
    return false;
}

// Puts nodes that were made apart in front of a list, or behind it.
void attach_nodes(ListVal& list, ListVal& made, bool left) {
    if (!made.head) return;
    ListNode* edge = left ? list.head : list.tail;
    // For readers that go on in slices (store/list_pins.h): a link of the edge changes, the other nodes are new.
    list.keep_links(edge);
    if (list.pins)
        for (ListNode* node = made.head; node; node = node->next) list.born(node);
    if (left) {
        made.tail->next = edge;
        (edge ? edge->prev : list.tail) = made.tail;
        list.head = made.head;
    } else {
        made.head->prev = edge;
        (edge ? edge->next : list.head) = made.head;
        list.tail = made.tail;
    }
    list.node_allocation_bytes += made.node_allocation_bytes;
    made.head = made.tail = nullptr;
    made.node_allocation_bytes = 0;
}

bool append_all_expanded(const CollectionRef& source, ListVal& destination,
                         const CompactLimit& limit) {
    for (ListCursor cur = ListCursor::edge(source, false); cur.valid(); cur.next()) {
        Compact::Entry entry;
        if (!cur.get(entry) || !expanded_push(destination, entry.value, false, limit)) return false;
    }
    return true;
}

// Elements go into a list outside its key's object where the list stands. A push costs what it
// pushes, and not the pack or the edge node that it goes to. What can fail comes first: room in the
// pack for those that it still takes, nodes of their own for the others, and the memory limit's
// consent to both. After that nothing fails, so a push that is refused leaves the list as it was.
//   at(i)    the i-th element
//   packed   the list stays one pack with them
//   store    asked for the memory; null when that has been done, or is done with the whole value
//   leaves   bytes that the caller takes out of the list right afterwards
template <class At>
XshardElementResult push_elements(FlatStore* store, KvObj* object, bool left, uint32_t count, At at,
                                  bool packed, const CompactLimit& limit, size_t leaves = 0) {
    auto& list = *CollectionRef(object).external_as<ListVal>();
    const auto allowed = [&](size_t before, size_t after) {
        return !store || store->admit_collection_resize(object, before + leaves, after);
    };
    const bool one_pack = list.encoding() == CollectionEncoding::Compact;
    if (one_pack && !packed) {
        ListVal nodes;
        if (!append_all_expanded(CollectionRef(object), nodes, limit))
            return XshardElementResult::Oom;
        for (uint32_t i = 0; i < count; ++i)
            if (!expanded_push(nodes, at(i), left, limit)) return XshardElementResult::Oom;
        if (!allowed(list.compact().capacity_bytes(), nodes.node_allocation_bytes))
            return XshardElementResult::Maxmemory;
        adopt_nodes(list, nodes);
        list.promote(CollectionEncoding::Deque, list.node_allocation_bytes);
    } else {
        ListNode* edge = one_pack ? nullptr : left ? list.head : list.tail;
        Compact& pack = one_pack ? list.mutable_compact() : edge->values;
        // The edge node takes elements until one does not fit. That one opens a new edge.
        uint32_t fit = 0;
        uint64_t bytes = 0;
        for (; fit < count; ++fit) {
            const uint32_t size = Compact::entry_encoded_size(at(fit).n);
            if (edge &&
                !node_takes(pack.size() + fit, pack.encoded_bytes() + bytes, at(fit), limit))
                break;
            bytes += size;
        }
        ListVal nodes;
        for (uint32_t i = fit; i < count; ++i)
            if (!expanded_push(nodes, at(i), left, limit)) return XshardElementResult::Oom;
        const size_t before = pack.capacity_bytes();
        if (!allowed(before,
                     (fit ? pack.capacity_with(fit, bytes) : before) + nodes.node_allocation_bytes))
            return XshardElementResult::Maxmemory;
        if (fit && !pack.reserve(left, fit, bytes)) return XshardElementResult::Oom;
        if (one_pack) {
            for (uint32_t i = 0; i < fit; ++i)
                if (!(left ? pack.prepend(at(i)) : pack.append(at(i)))) std::abort();
            return XshardElementResult::Ok;
        }
        list.node_allocation_bytes += pack.capacity_bytes() - before;
        for (uint32_t i = 0; i < fit; ++i)
            if (!expanded_push(list, at(i), left, limit)) std::abort();
        attach_nodes(list, nodes, left);
    }
    for (uint32_t i = 0; i < count; ++i)
        list.note_expanded_insert(at(i).n, list.node_allocation_bytes);
    return XshardElementResult::Ok;
}

template <bool kNotify>
bool externalize_list(Shard& shard, Op& op, KvObj*& object) {
    CollectionRef source(object);
    if (!source.is_embedded()) return true;
    auto* value = new (std::nothrow) ListVal;
    if (!value) {
        reply_oom(op);
        return false;
    }
    for (const Compact::Entry& entry : source.compact()) {
        if (!value->append(entry.value)) {
            delete value;
            reply_oom(op);
            return false;
        }
    }
    KvObj* replacement = kvobj_new_list(
        object->key(), value, shard.store().deadline(op.hash, object), object->has_ttl_slot());
    if (!replacement) {
        delete value;
        reply_oom(op);
        return false;
    }
    replacement->set_eviction_meta(shard.store().eviction_score(object));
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

bool normalize_index(int64_t index, uint32_t size, uint32_t& normalized) {
    int64_t value = index;
    if (value < 0) value += static_cast<int64_t>(size);
    if (value < 0 || static_cast<uint64_t>(value) >= size) return false;
    normalized = static_cast<uint32_t>(value);
    return true;
}

bool normalize_range(int64_t start, int64_t stop, uint32_t size, uint32_t& first, uint32_t& count) {
    if (!size) return false;
    if (start < 0) start += static_cast<int64_t>(size);
    if (stop < 0) stop += static_cast<int64_t>(size);
    if (start < 0) start = 0;
    if (start > stop || start >= static_cast<int64_t>(size) || stop < 0) return false;
    if (stop >= static_cast<int64_t>(size)) stop = static_cast<int64_t>(size) - 1;
    first = static_cast<uint32_t>(start);
    count = static_cast<uint32_t>(stop - start + 1);
    return true;
}

// The cursor of a large list (pinned_read.h): its nodes through the registry of its versions
// (store/list_pins.h), resolved anew in every slice. A list that is one pack has PackedRows.
class ListRows final : public RowCursor<ListRows> {
    static constexpr uint32_t kLast = UINT32_MAX;
    ListVersion version_;
    const ListNode* node_;
    uint32_t local_;  // the next row in the current node; kLast: the last one it has
    bool reverse_;

public:
    ListRows(ListVal& list, const ListCursor& from, bool reverse)
        : version_(list), node_(from.node()), local_(from.local()), reverse_(reverse) {
        kind = slices::List;
    }
    template <class Fn>
    void each(uint32_t n, Fn&& fn) {
        while (n) {
            if (!node_) std::abort();  // fewer rows than the version had
            const auto view = version_.view(node_);
            const Compact* values = view.values;
            const ListNode* onward = reverse_ ? view.prev : view.next;
            const uint32_t size = values->size();
            if (local_ == kLast) local_ = size - 1;
            Compact::Entry entry;
            if (local_ >= size || !values->at(local_, entry)) std::abort();
            bool over = false;  // the node, not the list
            if (!reverse_) {
                uint32_t logical = values->logical(entry);
                for (;;) {
                    fn(PinnedRow{entry.value, {}, 0});
                    logical += entry.span;
                    if ((over = ++local_ == size) || !--n) break;
                    if (!values->at_known_offset(logical, local_, entry)) std::abort();
                }
            } else {
                for (;;) {
                    fn(PinnedRow{entry.value, {}, 0});
                    if ((over = !local_)) break;
                    --local_;
                    if (!--n) break;
                    if (!values->at(local_, entry)) std::abort();
                }
            }
            if (!over) return;
            --n;
            node_ = onward;
            local_ = reverse_ ? kLast : 0;
        }
    }
};

}  // namespace

PinnedReadPtr pin_list(KvObj* object, uint32_t first, uint32_t count, bool reverse) try {
    const CollectionRef list(object);
    const uint32_t at = reverse ? list.entries() - 1 - first : first;
    if (list.encoding() == CollectionEncoding::Compact) {
        const auto text = [](Slice entry, char*) -> PinnedRow { return {entry, {}, 0}; };
        return pin_packed(slices::List, list.compact(), text, at, count, reverse);
    }
    auto rows = std::make_shared<ListRows>(*list.external_as<ListVal>(), ListCursor::seek(list, at), reverse);
    rows->count = count;
    rows->bytes = uint64_t(slices::Wide(list.payload_bytes()) * count / list.entries());
    return rows;
} catch (const std::bad_alloc&) {
    return nullptr;
}

namespace {

template <bool kNotify>
void push_generic(Shard& shard, Op& op, bool left, bool only_existing) try {
    KvObj* object = shard.store_find<kNotify>(op.hash, op.key());
    if (!obj_type_check(object, Type::List, op.sink())) return;
    if (!list_writable(shard, object)) {
        reply_oom(op);
        return;
    }
    if (!object && only_existing) {
        reply_int(op.sink(), 0);
        return;
    }

    const uint32_t added = op.argc() - 2;
    uint64_t incoming_payload = 0;
    for (uint32_t i = 2; i < op.argc(); i++) incoming_payload += op.arg(i).n;

    if (!object) {
        auto* list = new (std::nothrow) ListVal;
        if (!list) {
            reply_oom(op);
            return;
        }
        const CompactLimit& limit = shard.type_limits().list;
        if (list->list_fits(limit, added, 7 + incoming_payload)) {
            for (uint32_t i = 2; i < op.argc(); i++) {
                const bool ok = left ? list->prepend(op.arg(i)) : list->append(op.arg(i));
                if (!ok) {
                    delete list;
                    reply_oom(op);
                    return;
                }
            }
        } else {
            for (uint32_t i = 2; i < op.argc(); i++) {
                if (!expanded_push(*list, op.arg(i), left, shard.type_limits().list)) {
                    delete list;
                    reply_oom(op);
                    return;
                }
            }
            const uint64_t allocation = list->node_allocation_bytes;
            list->promote(CollectionEncoding::Deque, allocation);
            for (uint32_t i = 2; i < op.argc(); i++)
                list->note_expanded_insert(op.arg(i).n, allocation);
        }

        const uint32_t final_entries = list->entries();
        KvObj* fresh = kvobj_adopt_list(op.key(), list);
        if (!fresh) {
            delete list;
            reply_oom(op);
            return;
        }
        const FlatStore::InsertResult inserted_ = shard.store_insert<kNotify>(op.hash, fresh);
        if (inserted_ != FlatStore::InsertResult::Inserted) {
            kvobj_free(fresh);
            if (inserted_ == FlatStore::InsertResult::MaxmemoryOom)
                reply_maxmemory_oom(op);
            else
                reply_err(op.sink(), "ERR keyspace insert failed");
            return;
        }
        if constexpr (kNotify)
            notify_record(shard, op, NOTIFY_LIST,
                          left ? NotifyEventId::Lpush : NotifyEventId::Rpush, op.key());
        reply_int(op.sink(), final_entries);
        if (shard.has_blocking_waiters()) blocking_publish_list_op(shard, op);
        return;
    }

    CollectionRef before = list_value(object);
    const uint64_t resulting_encoded = before.compact().encoded_bytes() + [&] {
        uint64_t bytes = 0;
        for (uint32_t i = 2; i < op.argc(); i++) bytes += Compact::entry_encoded_size(op.arg(i).n);
        return bytes;
    }();
    const CompactLimit& limit = shard.type_limits().list;
    if (static_cast<uint64_t>(before.entries()) + added > std::numeric_limits<uint32_t>::max()) {
        reply_err(op.sink(), "ERR list exceeds maximum allowed size");
        return;
    }
    const bool packed = list_takes(before, added, incoming_payload, limit);
    // A list inside its key's object stays there if it can. Else it gets a value of its own first.
    CollectionEdit edit;
    if (before.is_embedded()) {
        if (!packed || resulting_encoded > kCollectionEmbedMax)
            edit.stage<ListVal>(object, [](CollectionRef, ListVal&) {});
        else if (shard.store().read_local_enabled() ||
                 !before.embedded_bytes_fit(resulting_encoded))
            edit.stage_embedded(object, resulting_encoded);
    }
    CollectionRef list = list_value(object);
    ObjectSizeTracker size_tracker(shard.store(), edit.tracked(object));
    if (list.is_embedded()) {
        for (uint32_t i = 2; i < op.argc(); i++)
            if (!(left ? list.prepend(op.arg(i)) : list.append(op.arg(i)))) {
                reply_oom(op);
                return;
            }
    } else {
        const auto pushed = push_elements(
            edit.tracked(object) ? &shard.store() : nullptr, object, left, added,
            [&](uint32_t i) { return op.arg(i + 2); }, packed, limit);
        if (pushed != XshardElementResult::Ok) {
            if (pushed == XshardElementResult::Maxmemory)
                reply_maxmemory_oom(op);
            else
                reply_oom(op);
            return;
        }
    }
    const uint32_t entries = list.entries();
    size_tracker
        .finish();  // before a waiting client can take the last element, and the list with it
    if (!edit.commit<kNotify>(shard, op)) return;
    if constexpr (kNotify)
        notify_record(shard, op, NOTIFY_LIST, left ? NotifyEventId::Lpush : NotifyEventId::Rpush,
                      op.key());
    reply_int(op.sink(), entries);
    if (shard.has_blocking_waiters()) blocking_publish_list_op(shard, op);
} catch (const std::bad_alloc&) {
    reply_oom(op);
}

template <bool kNotify>
void cmd_lpush(Shard& shard, Op& op) {
    push_generic<kNotify>(shard, op, true, false);
}
template <bool kNotify>
void cmd_rpush(Shard& shard, Op& op) {
    push_generic<kNotify>(shard, op, false, false);
}
template <bool kNotify>
void cmd_lpushx(Shard& shard, Op& op) {
    push_generic<kNotify>(shard, op, true, true);
}
template <bool kNotify>
void cmd_rpushx(Shard& shard, Op& op) {
    push_generic<kNotify>(shard, op, false, true);
}

template <bool kNotify>
void pop_generic(Shard& shard, Op& op, bool left) {
    if (op.argc() > 3) {
        reply_err(op.sink(), left ? "ERR wrong number of arguments for 'lpop' command"
                                  : "ERR wrong number of arguments for 'rpop' command");
        return;
    }
    const bool has_count = op.argc() == 3;
    int64_t requested = 1;
    if (has_count) {
        // getRangeLongFromObject(0, LONG_MAX, msg): redis answers BOTH failures -- an unparseable
        // count and a well-formed negative one -- with the range message, never the generic one.
        if (!parse_i64(op.arg(2), requested) || requested < 0) {
            reply_err(op.sink(), "ERR value is out of range, must be positive");
            return;
        }
    }

    KvObj* object = shard.store_find<kNotify>(op.hash, op.key());
    if (!object) {
        if (has_count)
            reply_null_array(op.sink(), op.resp3());
        else
            reply_null(op.sink(), op.resp3());
        return;
    }
    if (!obj_type_check(object, Type::List, op.sink())) return;
    if (!list_writable(shard, object)) {
        reply_oom(op);
        return;
    }
    CollectionRef list = list_value(object);
    ObjectSizeTracker size_tracker(shard.store(), object);

    if (!list.entries()) {
        if (has_count)
            reply_null_array(op.sink(), op.resp3());
        else
            reply_null(op.sink(), op.resp3());
        size_tracker.finish();
        shard.store_erase<kNotify>(op.hash, op.key());
        return;
    }

    const uint32_t amount = has_count ? static_cast<uint32_t>(std::min<uint64_t>(
                                            static_cast<uint64_t>(requested), list.entries()))
                                      : 1;
    if (has_count) reply_array_header(op.sink(), amount);
    if (!amount) return;

    for (uint32_t i = 0; i < amount; i++) {
        Compact::Entry edge;
        const bool found = list.encoding() == CollectionEncoding::Compact
                               ? (left ? list.compact().first(edge) : list.compact().last(edge))
                               : expanded_edge(*list.external_as<ListVal>(), left, edge);
        if (!found) break;
        reply_bulk(op.sink(), edge.value);

        uint32_t payload = 0;
        if (list.encoding() == CollectionEncoding::Compact) {
            if (left)
                list.pop_front(&payload);
            else
                list.pop_back(&payload);
        } else {
            ListVal* expanded = list.external_as<ListVal>();
            expanded_pop(*expanded, left, payload);
            expanded->note_expanded_delete(payload, expanded->node_allocation_bytes);
        }
    }
    demote_shrunk_list(list, shard.type_limits().list);
    if constexpr (kNotify)
        notify_record(shard, op, NOTIFY_LIST, left ? NotifyEventId::Lpop : NotifyEventId::Rpop,
                      op.key());
    if (!list.entries()) {
        size_tracker.finish();
        shard.store_erase<kNotify>(op.hash, op.key());
    }
}

template <bool kNotify>
void cmd_lpop(Shard& shard, Op& op) {
    pop_generic<kNotify>(shard, op, true);
}
template <bool kNotify>
void cmd_rpop(Shard& shard, Op& op) {
    pop_generic<kNotify>(shard, op, false);
}

template <bool kNotify>
void cmd_llen(Shard& shard, Op& op) {
    KvObj* object = shard.store_find_read<kNotify>(op.hash, op.key());
    if (!obj_type_check(object, Type::List, op.sink())) return;
    reply_int(op.sink(), object ? list_value(object).entries() : 0);
}

template <bool kNotify>
void cmd_lindex(Shard& shard, Op& op) {
    KvObj* object = shard.store_find_read<kNotify>(op.hash, op.key());
    if (!object) {
        reply_null(op.sink(), op.resp3());
        return;
    }
    if (!obj_type_check(object, Type::List, op.sink())) return;
    int64_t index = 0;
    if (!parse_i64(op.arg(2), index)) {
        reply_integer_error(op);
        return;
    }

    CollectionRef list = list_value(object);
    uint32_t normalized = 0;
    if (!normalize_index(index, list.entries(), normalized)) {
        reply_null(op.sink(), op.resp3());
        return;
    }
    ListCursor cur = ListCursor::seek(list, normalized);
    Compact::Entry entry;
    if (!cur.get(entry)) {
        reply_null(op.sink(), op.resp3());
        return;
    }
    reply_bulk(op.sink(), entry.value);
}

[[gnu::cold]] [[gnu::noinline]] bool lrange_in_slices(Op& op, KvObj* object, uint32_t first,
                                                      uint32_t count) {
    return reply_rows_in_slices(op, pin_list(object, first, count, false), RowShape::Name);
}

template <bool kNotify>
void cmd_lrange(Shard& shard, Op& op) {
    int64_t start = 0, stop = 0;
    if (!parse_i64(op.arg(2), start) || !parse_i64(op.arg(3), stop)) {
        reply_integer_error(op);
        return;
    }
    KvObj* object = shard.store_find_read<kNotify>(op.hash, op.key());
    if (!object) {
        reply_array_header(op.sink(), 0);
        return;
    }
    if (!obj_type_check(object, Type::List, op.sink())) return;

    CollectionRef list = list_value(object);
    const uint32_t size = list.entries();
    uint32_t first = 0, count = 0;
    if (!normalize_range(start, stop, size, first, count)) {
        reply_array_header(op.sink(), 0);
        return;
    }
    reply_array_header(op.sink(), count);
    ListCursor cur = ListCursor::seek(list, first);
    if (collection_yielding(op, slices::sized(slices::List, list.payload_bytes(), size), count) &&
        lrange_in_slices(op, object, first, count))
        return;
    for (uint32_t i = 0; i < count && cur.valid(); i++, cur.next()) {
        Compact::Entry entry;
        if (cur.get(entry)) reply_bulk(op.sink(), entry.value);
    }
}

enum class NodeEdit { Replace, Before, After };

// Prepare one packed node or the nodes resulting from its split. Never
// copy an oversized neighbour to insert beside it. No allocation follows
// the splice, including when an edge or the sole node is replaced.
bool edit_node(Shard& shard, Op& op, CollectionRef list, ListNode* node,
               const Compact::Entry& pivot, Slice value, NodeEdit kind) {
    const auto& limit = shard.type_limits().list;
    auto& live = *list.external_as<ListVal>();
    const bool replace = kind == NodeEdit::Replace;
    const bool before = kind == NodeEdit::Before;
    const auto old = good_size(sizeof(ListNode)) + node->values.capacity_bytes();
    const bool fits = replace ? node->values.encoded_bytes() - pivot.span +
                                            Compact::entry_encoded_size(value.n) <=
                                        limit.max_value &&
                                    node->values.size() <= limit.max_entries
                              : node_can_insert(node, value, limit);
    const bool beside =
        !replace && !fits && (before ? !pivot.index : pivot.index + 1 == node->values.size());
    ListVal staged;
    if (fits) {
        staged.head = staged.tail = new ListNode;
        auto& pack = staged.head->values;
        pack = node->values;
        const bool ok = replace  ? pack.replace(pivot, value)
                        : before ? pack.insert_before(pivot, value)
                                 : pack.insert_after(pivot, value);
        if (!ok) throw std::bad_alloc();
        staged.node_allocation_bytes = good_size(sizeof(ListNode)) + pack.capacity_bytes();
    } else if (beside) {
        if (!expanded_push(staged, value, false, limit)) throw std::bad_alloc();
    } else {
        for (const auto& row : node->values) {
            if (row.index == pivot.index && before && !expanded_push(staged, value, false, limit))
                throw std::bad_alloc();
            const auto text = replace && row.index == pivot.index ? value : row.value;
            if (!expanded_push(staged, text, false, limit)) throw std::bad_alloc();
            if (row.index == pivot.index && kind == NodeEdit::After &&
                !expanded_push(staged, value, false, limit))
                throw std::bad_alloc();
        }
    }
    const auto removed = beside ? 0 : old;
    if (!shard.store().admit_collection_resize(list.object(), removed,
                                               staged.node_allocation_bytes)) {
        reply_maxmemory_oom(op);
        return false;
    }
    auto* prev = beside && !before ? node : node->prev;
    auto* next = beside && before ? node : node->next;
    // Readers that go on in slices keep the links that change and the node that leaves.
    live.keep_links(prev);
    live.keep_links(next);
    staged.head->prev = prev;
    staged.tail->next = next;
    (prev ? prev->next : live.head) = staged.head;
    (next ? next->prev : live.tail) = staged.tail;
    if (live.pins)
        for (ListNode* fresh = staged.head;; fresh = fresh->next) {
            live.born(fresh);
            if (fresh == staged.tail) break;
        }
    staged.head = staged.tail = nullptr;
    live.node_allocation_bytes =
        live.node_allocation_bytes - removed + staged.node_allocation_bytes;
    if (replace)
        live.note_expanded_replace(pivot.value.n, value.n, live.node_allocation_bytes);
    else
        live.note_expanded_insert(value.n, live.node_allocation_bytes);
    if (!beside) live.drop(node);
    return true;
}

void stage_list_edit(Shard& shard, KvObj*& object, CollectionEdit& edit, uint64_t bytes,
                     bool fits) {
    const CollectionRef old(object);
    if (old.is_embedded() && fits && bytes <= kCollectionEmbedMax) {
        if (shard.store().read_local_enabled() || !old.embedded_bytes_fit(bytes))
            edit.stage_embedded(object, bytes);
    } else {
        edit.stage<ListVal>(object, [](CollectionRef, ListVal&) {});
    }
}

template <bool kNotify>
void cmd_lset(Shard& shard, Op& op) try {
    KvObj* object = shard.store_find<kNotify>(op.hash, op.key());
    if (!object) {
        reply_err(op.sink(), "ERR no such key");
        return;
    }
    if (!obj_type_check(object, Type::List, op.sink())) return;
    if (!list_writable(shard, object)) {
        reply_oom(op);
        return;
    }
    int64_t index = 0;
    if (!parse_i64(op.arg(2), index)) {
        reply_integer_error(op);
        return;
    }

    CollectionRef initial = list_value(object);
    uint32_t normalized = 0;
    if (!normalize_index(index, initial.entries(), normalized)) {
        reply_err(op.sink(), "ERR index out of range");
        return;
    }
    ListCursor old_cursor = ListCursor::seek(initial, normalized);
    Compact::Entry old_entry;
    if (!old_cursor.get(old_entry)) {
        reply_err(op.sink(), "ERR index out of range");
        return;
    }
    const uint32_t old_payload = old_entry.value.n;
    const Slice replacement = op.arg(3);
    CollectionEdit edit;
    const auto& limit = shard.type_limits().list;
    const bool fits = list_takes(initial, 1, replacement.n, limit);
    if (initial.encoding() == CollectionEncoding::Compact &&
        (!fits || replacement.n > old_payload || shard.store().read_local_enabled()))
        stage_list_edit(shard, object, edit,
                        initial.compact().encoded_bytes() - old_entry.span +
                            Compact::entry_encoded_size(replacement.n),
                        fits);
    CollectionRef list(object);
    ObjectSizeTracker tracker(shard.store(), edit.tracked(object));
    if (old_cursor.node()) {
        if (replacement.n <= old_payload && !shard.store().read_local_enabled() &&
            old_cursor.node()->values.encoded_bytes() <= limit.max_value &&
            old_cursor.node()->values.size() <= limit.max_entries) {
            auto& live = *list.external_as<ListVal>();
            live.keep(old_cursor.node());
            if (!old_cursor.node()->values.replace(old_entry, replacement)) throw std::bad_alloc();
            live.note_expanded_replace(old_payload, replacement.n, live.node_allocation_bytes);
        } else if (!edit_node(shard, op, list, old_cursor.node(), old_entry, replacement,
                              NodeEdit::Replace))
            return;
    } else if (fits) {
        Compact::Entry direct;
        if (!list.compact().at(normalized, direct) || !list.replace(direct, replacement))
            throw std::bad_alloc();
    } else {
        auto& expanded = *list.external_as<ListVal>();
        for (const auto& row : list.compact()) {
            if (!expanded_push(expanded, row.index == normalized ? replacement : row.value, false,
                               limit))
                throw std::bad_alloc();
        }
        expanded.promote(CollectionEncoding::Deque, expanded.node_allocation_bytes);
        expanded.note_expanded_replace(old_payload, replacement.n, expanded.node_allocation_bytes);
    }
    demote_shrunk_list(list, shard.type_limits().list);
    if (!edit.commit<kNotify>(shard, op)) return;
    if constexpr (kNotify) notify_record(shard, op, NOTIFY_LIST, NotifyEventId::Lset, op.key());
    reply_ok(op.sink());
} catch (const std::bad_alloc&) {
    reply_oom(op);
}

template <bool kNotify>
void cmd_linsert(Shard& shard, Op& op) try {
    bool before = false;
    if (op.arg(2).eq_icase("before"))
        before = true;
    else if (!op.arg(2).eq_icase("after")) {
        reply_syntax(op.sink());
        return;
    }

    KvObj* object = shard.store_find<kNotify>(op.hash, op.key());
    if (!object) {
        reply_int(op.sink(), 0);
        return;
    }
    if (!obj_type_check(object, Type::List, op.sink())) return;
    if (!list_writable(shard, object)) {
        reply_oom(op);
        return;
    }
    CollectionRef initial = list_value(object);
    CollectionEdit edit;
    if (initial.encoding() == CollectionEncoding::Compact) {
        const auto bytes =
            initial.compact().encoded_bytes() + Compact::entry_encoded_size(op.arg(4).n);
        stage_list_edit(shard, object, edit, bytes,
                        list_takes(initial, 1, op.arg(4).n, shard.type_limits().list));
    }
    CollectionRef list(object);
    ObjectSizeTracker size_tracker(shard.store(), edit.tracked(object));

    // Redis performs the append-size conversion before seeking the pivot so it never has to keep
    // a compact iterator alive across promotion. Consequently, a missing pivot may still leave a
    // one-way encoding promotion behind; preserve that observable OBJECT ENCODING behavior.
    if (list.encoding() == CollectionEncoding::Compact &&
        !list_takes(list, 1, op.arg(4).n, shard.type_limits().list)) {
        ListVal staging;
        if (!append_all_expanded(list, staging, shard.type_limits().list)) {
            reply_oom(op);
            return;
        }
        ListVal* expanded = list.external_as<ListVal>();
        adopt_nodes(*expanded, staging);
        expanded->promote(CollectionEncoding::Deque, expanded->node_allocation_bytes);
    }

    auto cur = ListCursor::edge(list, false);
    Compact::Entry pivot;
    for (; cur.valid(); cur.next())
        if (cur.get(pivot) && pivot.value == op.arg(3)) break;
    if (!cur.valid()) {
        if (!edit.commit<kNotify>(shard, op)) return;
        reply_int(op.sink(), -1);
        return;
    }
    if (list.entries() == UINT32_MAX) {
        reply_err(op.sink(), "ERR list exceeds maximum allowed size");
        return;
    }
    const Slice inserted = op.arg(4);
    if (cur.node()) {
        if (!edit_node(shard, op, list, cur.node(), pivot, inserted,
                       before ? NodeEdit::Before : NodeEdit::After))
            return;
    } else if (!(before ? list.insert_before(pivot, inserted)
                        : list.insert_after(pivot, inserted))) {
        throw std::bad_alloc();
    }
    const auto count = list.entries();
    if (!edit.commit<kNotify>(shard, op)) return;
    if constexpr (kNotify) notify_record(shard, op, NOTIFY_LIST, NotifyEventId::Linsert, op.key());
    reply_int(op.sink(), count);
} catch (const std::bad_alloc&) {
    reply_oom(op);
}

template <bool kNotify>
void cmd_lrem(Shard& shard, Op& op) {
    int64_t requested = 0;
    if (!parse_i64(op.arg(2), requested)) {
        reply_integer_error(op);
        return;
    }
    if (requested == std::numeric_limits<int64_t>::min()) {
        reply_non_min_i64(op);
        return;
    }

    KvObj* object = shard.store_find<kNotify>(op.hash, op.key());
    if (!object) {
        reply_int(op.sink(), 0);
        return;
    }
    if (!obj_type_check(object, Type::List, op.sink())) return;
    if (!list_writable(shard, object)) {
        reply_oom(op);
        return;
    }
    CollectionRef list = list_value(object);
    ObjectSizeTracker size_tracker(shard.store(), object);

    const auto original = list.entries();
    const bool reverse = requested < 0;
    const auto limit = requested ? uint64_t(reverse ? -requested : requested) : UINT64_MAX;
    uint32_t remove_count = 0;
    // Scan from the requested end and stop as soon as the quota is met.
    // Deletion never grows a pack or allocates a replacement chain.
    // A node that loses an element is kept once for readers that go on in slices (list_pins.h).
    auto remove = [&](CompactView pack, ListVal* live = nullptr, ListNode* node = nullptr) {
        uint32_t index = reverse ? pack.size() : 0;
        while (remove_count < limit && (reverse ? index != 0 : index < pack.size())) {
            Compact::Entry row;
            if (reverse) --index;
            if (!pack.at(index, row)) std::abort();
            if (row.value == op.arg(3)) {
                if (node) {
                    live->keep(node);
                    node = nullptr;
                }
                if (!pack.erase(row)) std::abort();
                ++remove_count;
            } else if (!reverse)
                ++index;
        }
    };
    if (list.encoding() == CollectionEncoding::Compact) {
        remove(list.compact());
    } else {
        auto& live = *list.external_as<ListVal>();
        auto* node = reverse ? live.tail : live.head;
        while (node && remove_count < limit) {
            auto* next = reverse ? node->prev : node->next;
            remove(CompactView(&node->values), &live, node);
            if (node->values.empty()) {
                live.keep_links(node->prev);
                live.keep_links(node->next);
                (node->prev ? node->prev->next : live.head) = node->next;
                (node->next ? node->next->prev : live.tail) = node->prev;
                live.node_allocation_bytes -=
                    good_size(sizeof(ListNode)) + node->values.capacity_bytes();
                live.drop(node);
            }
            node = next;
        }
        live.note_expanded_delete_many(remove_count, uint64_t(remove_count) * op.arg(3).n,
                                       live.node_allocation_bytes);
    }
    if (!remove_count) {
        reply_int(op.sink(), 0);
        return;
    }
    if (remove_count == original) {
        if constexpr (kNotify) notify_record(shard, op, NOTIFY_LIST, NotifyEventId::Lrem, op.key());
        reply_int(op.sink(), remove_count);
        size_tracker.finish();
        shard.store_erase<kNotify>(op.hash, op.key());
        return;
    }

    demote_shrunk_list(list, shard.type_limits().list);
    if constexpr (kNotify) notify_record(shard, op, NOTIFY_LIST, NotifyEventId::Lrem, op.key());
    reply_int(op.sink(), remove_count);
}

template <bool kNotify>
void cmd_ltrim(Shard& shard, Op& op) {
    int64_t start = 0, stop = 0;
    if (!parse_i64(op.arg(2), start) || !parse_i64(op.arg(3), stop)) {
        reply_integer_error(op);
        return;
    }
    KvObj* object = shard.store_find<kNotify>(op.hash, op.key());
    if (!object) {
        reply_ok(op.sink());
        return;
    }
    if (!obj_type_check(object, Type::List, op.sink())) return;
    if (!list_writable(shard, object)) {
        reply_oom(op);
        return;
    }
    CollectionRef list = list_value(object);
    ObjectSizeTracker size_tracker(shard.store(), object);

    uint32_t first = 0, keep = 0;
    if (!normalize_range(start, stop, list.entries(), first, keep)) {
        if constexpr (kNotify)
            notify_record(shard, op, NOTIFY_LIST, NotifyEventId::Ltrim, op.key());
        size_tracker.finish();
        shard.store_erase<kNotify>(op.hash, op.key());
        reply_ok(op.sink());
        return;
    }
    if (first == 0 && keep == list.entries()) {
        demote_shrunk_list(list, shard.type_limits().list);
        if constexpr (kNotify)
            notify_record(shard, op, NOTIFY_LIST, NotifyEventId::Ltrim, op.key());
        reply_ok(op.sink());
        return;
    }

    const auto removed = list.entries() - keep;
    uint64_t payload = 0;
    for (uint32_t i = 0; i < removed; ++i) {
        const bool left = i < first;
        uint32_t n = 0;
        if (list.encoding() == CollectionEncoding::Compact) {
            if (left)
                list.pop_front();
            else
                list.pop_back();
        } else {
            expanded_pop(*list.external_as<ListVal>(), left, n);
            payload += n;
        }
    }
    if (list.encoding() == CollectionEncoding::Deque) {
        auto& live = *list.external_as<ListVal>();
        live.note_expanded_delete_many(removed, payload, live.node_allocation_bytes);
    }
    demote_shrunk_list(list, shard.type_limits().list);
    if constexpr (kNotify) notify_record(shard, op, NOTIFY_LIST, NotifyEventId::Ltrim, op.key());
    reply_ok(op.sink());
}

struct LposOptions {
    int64_t rank = 1;
    int64_t count = -1;
    int64_t maxlen = 0;
    bool count_given = false;
};

bool parse_lpos_options(Op& op, LposOptions& options) {
    for (uint32_t i = 3; i < op.argc(); i++) {
        const Slice option = op.arg(i);
        const bool is_rank = option.eq_icase("rank");
        const bool is_count = option.eq_icase("count");
        const bool is_maxlen = option.eq_icase("maxlen");
        if (!is_rank && !is_count && !is_maxlen) {
            reply_syntax(op.sink());
            return false;
        }
        if (i + 1 >= op.argc()) {
            reply_syntax(op.sink());
            return false;
        }
        int64_t value = 0;
        const bool parsed = parse_i64(op.arg(++i), value);
        if (!parsed) {
            // COUNT and MAXLEN name themselves for every failure (redis passes their message to
            // getRangeLongFromObject); RANK has no message and falls back to the generic one.
            if (is_count) {
                reply_err(op.sink(), "ERR COUNT can't be negative");
                return false;
            }
            if (is_maxlen) {
                reply_err(op.sink(), "ERR MAXLEN can't be negative");
                return false;
            }
            reply_integer_error(op);
            return false;
        }
        if (is_rank) {
            if (value == std::numeric_limits<int64_t>::min()) {
                reply_non_min_i64(op);
                return false;
            }
            if (!value) {
                reply_err(
                    op.sink(),
                    "ERR RANK can't be zero: use 1 to start from the first match, 2 from the second ... or use negative to start from the end of the list");
                return false;
            }
            options.rank = value;
        } else if (is_count) {
            if (value < 0) {
                reply_err(op.sink(), "ERR COUNT can't be negative");
                return false;
            }
            options.count = value;
            options.count_given = true;
        } else if (is_maxlen) {
            if (value < 0) {
                reply_err(op.sink(), "ERR MAXLEN can't be negative");
                return false;
            }
            options.maxlen = value;
        }
    }
    return true;
}

// What LPOS has found so far. The loop is a function of its own: its variables stay in registers.
struct LposSearch {
    Slice needle;
    uint64_t rank, limit;
    uint32_t position;
    int step;
    uint64_t matches;
    std::vector<uint32_t> found;

    // At most n rows, a gather at a time, and none behind the answer. Returns how many it was.
    uint32_t look(PinnedRead& rows, uint32_t n) {
        const Slice wanted = needle;
        uint32_t seen = 0;
        while (seen < n && found.size() < limit) {
            const uint32_t some = std::min(n - seen, rounds::width);
            uint32_t here = position;
            rows.next(some, [&](const PinnedRow& row) {
                if (row.name == wanted && ++matches >= rank && found.size() < limit)
                    found.push_back(here);
                here += step;
            });
            position = here;
            seen += some;
        }
        return seen;
    }
};
// The rest of an LPOS that did not find its answer in the first short stretch: the work is in slices, the
// short answer comes at the end.
LongWork long_lpos(Op& op, PinnedReadPtr rows, LposOptions options, uint32_t position, uint64_t matches,
                   std::vector<uint32_t> before) {
    const bool reverse = options.rank < 0;
    LposSearch search{.needle = op.arg(2),  // the arguments stay until the reply is complete
                      .rank = static_cast<uint64_t>(reverse ? -options.rank : options.rank),
                      .limit = !options.count_given ? 1
                               : options.count      ? static_cast<uint64_t>(options.count)
                                                    : UINT64_MAX,
                      .position = position,
                      .step = reverse ? -1 : 1,
                      .matches = matches,
                      .found = std::move(before)};
    const auto& found = search.found;
    uint64_t left = co_await slices::ListScan;
    for (uint64_t at = 0; at < rows->count && found.size() < search.limit;) {
        const uint32_t n = search.look(*rows, static_cast<uint32_t>(std::min(left, rows->count - at)));
        at += n;
        left = co_await Units{n};
    }
    if (options.count_given) {
        reply_array_header(op.sink(), found.size());
        for (uint32_t here : found) reply_int(op.sink(), here);
    } else if (found.empty()) {
        reply_null(op.sink(), op.resp3());
    } else {
        reply_int(op.sink(), found.front());
    }
}
// The elements from `scanned` to `span`, counted from the end that the search starts at.
[[gnu::cold]] [[gnu::noinline]] bool lpos_in_slices(Op& op, KvObj* object, const LposOptions& options,
                                                    uint64_t scanned, uint64_t span, uint64_t matches,
                                                    const std::vector<uint32_t>& positions) try {
    const bool reverse = options.rank < 0;
    const auto first = static_cast<uint32_t>(scanned), rest = static_cast<uint32_t>(span - scanned);
    auto rows = pin_list(object, first, rest, reverse);
    if (!rows) return false;
    const uint32_t position = reverse ? CollectionRef(object).entries() - 1 - first : first;
    yield_work(op, slices::ListScan, long_lpos(op, std::move(rows), options, position, matches, positions), rest);
    return true;
} catch (const std::bad_alloc&) {
    return false;
}

template <bool kNotify>
void cmd_lpos(Shard& shard, Op& op) {
    LposOptions options;
    if (!parse_lpos_options(op, options)) return;

    KvObj* object = shard.store_find_read<kNotify>(op.hash, op.key());
    if (!object) {
        if (options.count_given)
            reply_array_header(op.sink(), 0);
        else
            reply_null(op.sink(), op.resp3());
        return;
    }
    if (!obj_type_check(object, Type::List, op.sink())) return;
    CollectionRef list = list_value(object);
    const bool reverse = options.rank < 0;
    const uint64_t wanted_rank =
        reverse ? static_cast<uint64_t>(-options.rank) : static_cast<uint64_t>(options.rank);
    uint64_t scanned = 0;
    uint64_t matches = 0;
    std::vector<uint32_t> positions;

    // The work is the number of elements looked at, not the size of the answer, and it is known only at the
    // end: the answer may lie at the front. So as many as count as short are looked at here and now, and
    // only if some are left after them is there anything long.
    const uint64_t span =
        options.maxlen ? std::min<uint64_t>(options.maxlen, list.entries()) : list.entries();
    uint64_t stop = collection_yielding(op, slices::ListScan, span) ? slices::targets[slices::ListScan].units : span;
    const Slice wanted = op.arg(2);
    for (ListCursor cur = ListCursor::edge(list, reverse); cur.valid(); cur.next()) {
        if (scanned == stop) {
            if (stop == span) break;
            if (lpos_in_slices(op, object, options, scanned, span, matches, positions)) return;
            stop = span;  // no memory for a version of the rest: then all of it here
        }
        scanned++;
        Compact::Entry entry;
        if (!cur.get(entry) || !(entry.value == wanted) || ++matches < wanted_rank) continue;
        if (!options.count_given) {
            reply_int(op.sink(), cur.position());
            return;
        }
        try {
            positions.push_back(cur.position());
        } catch (const std::bad_alloc&) {
            reply_oom(op);
            return;
        }
        if (options.count && positions.size() >= static_cast<uint64_t>(options.count)) break;
    }
    if (!options.count_given) {
        reply_null(op.sink(), op.resp3());
        return;
    }
    reply_array_header(op.sink(), positions.size());
    for (uint32_t position : positions) reply_int(op.sink(), position);
}

#define TOMO_HANDLER_PAIR(fn) fn<false>, 1, 1, 1, notify_handler<fn<true>>

static const CommandSpec /* TOMO_TOOL_BIND kTable */ kTable[] = {
    // name       min max flags               handler       first last step
    {"LPUSH", 3, -1, CmdFlags::Write | CmdFlags::DenyOom, TOMO_HANDLER_PAIR(cmd_lpush)},
    {"RPUSH", 3, -1, CmdFlags::Write | CmdFlags::DenyOom, TOMO_HANDLER_PAIR(cmd_rpush)},
    {"LPUSHX", 3, -1, CmdFlags::Write | CmdFlags::DenyOom, TOMO_HANDLER_PAIR(cmd_lpushx)},
    {"RPUSHX", 3, -1, CmdFlags::Write | CmdFlags::DenyOom, TOMO_HANDLER_PAIR(cmd_rpushx)},
    {"LPOP", 2, -1, CmdFlags::Write, TOMO_HANDLER_PAIR(cmd_lpop)},
    {"RPOP", 2, -1, CmdFlags::Write, TOMO_HANDLER_PAIR(cmd_rpop)},
    {"LLEN", 2, 2, CmdFlags::Readonly, TOMO_HANDLER_PAIR(cmd_llen)},
    {"LRANGE", 4, 4, CmdFlags::Readonly | CmdFlags::Pausable, TOMO_HANDLER_PAIR(cmd_lrange)},
    {"LINDEX", 3, 3, CmdFlags::Readonly, TOMO_HANDLER_PAIR(cmd_lindex)},
    {"LSET", 4, 4, CmdFlags::Write | CmdFlags::DenyOom, TOMO_HANDLER_PAIR(cmd_lset)},
    {"LINSERT", 5, 5, CmdFlags::Write | CmdFlags::DenyOom, TOMO_HANDLER_PAIR(cmd_linsert)},
    {"LREM", 4, 4, CmdFlags::Write, TOMO_HANDLER_PAIR(cmd_lrem)},
    {"LTRIM", 4, 4, CmdFlags::Write, TOMO_HANDLER_PAIR(cmd_ltrim)},
    {"LPOS", 3, -1, CmdFlags::Readonly | CmdFlags::Pausable, TOMO_HANDLER_PAIR(cmd_lpos)},
    {"BLPOP", 3, -1, CmdFlags::Write | CmdFlags::Blocking | CmdFlags::MultiShard, cmd_xshard_only,
     1, -2, 1},
    {"BRPOP", 3, -1, CmdFlags::Write | CmdFlags::Blocking | CmdFlags::MultiShard, cmd_xshard_only,
     1, -2, 1},
    {"BLMPOP", 5, -1, CmdFlags::Write | CmdFlags::Blocking | CmdFlags::MultiShard, cmd_xshard_only,
     3, -1, 1},
    {"BLMOVE", 6, 6,
     CmdFlags::Write | CmdFlags::DenyOom | CmdFlags::Blocking | CmdFlags::MultiShard,
     cmd_xshard_only, 1, 2, 1},
    {"BRPOPLPUSH", 4, 4,
     CmdFlags::Write | CmdFlags::DenyOom | CmdFlags::Blocking | CmdFlags::MultiShard,
     cmd_xshard_only, 1, 2, 1},
    {"LMPOP", 4, -1, CmdFlags::Write | CmdFlags::MultiShard, cmd_xshard_only, 2, -1, 1},
    {"LMOVE", 5, 5, CmdFlags::Write | CmdFlags::DenyOom | CmdFlags::MultiShard, cmd_xshard_only, 1,
     2, 1},
    {"RPOPLPUSH", 3, 3, CmdFlags::Write | CmdFlags::DenyOom | CmdFlags::MultiShard, cmd_xshard_only,
     1, 2, 1},
};

#undef TOMO_HANDLER_PAIR

}  // namespace

XshardPopResult xshard_pop_list(Shard& shard, Slice key, uint64_t hash, bool left, uint64_t count,
                                std::vector<std::string>& elements) {
    elements.clear();
    const bool notify = shard.notify_carrier() != nullptr;
    KvObj* object = notify ? shard.store_find<true>(hash, key) : shard.store().find(hash, key);
    if (!object) return XshardPopResult::Missing;
    if (static_cast<Type>(object->type) != Type::List) return XshardPopResult::WrongType;
    if (!list_writable(shard, object)) return XshardPopResult::Oom;
    CollectionRef list = list_value(object);
    if (!list.entries()) return XshardPopResult::Missing;
    const uint32_t take =
        static_cast<uint32_t>(std::min<uint64_t>(count, static_cast<uint64_t>(list.entries())));
    try {
        elements.reserve(take);
        for (ListCursor cur = ListCursor::edge(list, !left); cur.valid() && elements.size() < take;
             cur.next()) {
            Compact::Entry entry;
            if (!cur.get(entry)) return XshardPopResult::Oom;
            elements.emplace_back(entry.value.p, entry.value.n);
        }
    } catch (const std::bad_alloc&) {
        elements.clear();
        return XshardPopResult::Oom;
    }
    if (elements.size() != take) {
        elements.clear();
        return XshardPopResult::Oom;
    }

    ObjectSizeTracker size_tracker(shard.store(), object);
    for (uint32_t i = 0; i < take; i++) {
        uint32_t payload = 0;
        if (list.encoding() == CollectionEncoding::Compact) {
            if (left)
                list.pop_front(&payload);
            else
                list.pop_back(&payload);
        } else {
            ListVal* expanded = list.external_as<ListVal>();
            expanded_pop(*expanded, left, payload);
            expanded->note_expanded_delete(payload, expanded->node_allocation_bytes);
        }
    }
    demote_shrunk_list(list, shard.type_limits().list);
    if (Op* source = shard.notify_source())
        notify_record(shard, *source, NOTIFY_LIST, left ? NotifyEventId::Lpop : NotifyEventId::Rpop,
                      key);
    if (!list.entries()) {
        size_tracker.finish();
        if (notify)
            shard.store_erase<true>(hash, key);
        else
            shard.store().erase(hash, key);
    }
    return XshardPopResult::Popped;
}

// Freeze an expanded chain on its owner before the coordinator chooses
// the element. The shared block has exactly one destruction responsibility.
// The candidate shows what the current version shows, own nodes included.
bool xshard_list_candidate(Shard& shard, KvObj* object, KvObj*& result) try {
    auto& live = *CollectionRef(object).external_as<ListVal>();
    if (live.chain && live.take_chain()) {
        live.note_expanded_allocation(live.node_allocation_bytes);
        shard.store().recharge(object);
    }
    if (live.chain && !live.from && !list_writable(shard, object))
        return false;  // all of it is its own
    auto next = std::make_unique<ListVal>();
    static_cast<CompactValue&>(*next) = live;
    ListVal front, back;
    if (live.chain) {
        copy_nodes(live, live.head, live.from, front);
        copy_nodes(live, live.behind, nullptr, back);
    }
    auto* image =
        kvobj_new_list(object->key(), next.get(), object->expire_at_ms(), object->has_ttl_slot());
    if (!image) return false;
    auto& copy = *next.release();
    std::unique_ptr<KvObj, decltype(&kvobj_free)> owned(image, kvobj_free);
    if (!live.chain) live.share_chain();
    copy.chain = live.chain;
    copy.from = live.from;
    copy.to = live.to;
    copy.left_out = live.left_out;
    copy.node_allocation_bytes = live.node_allocation_bytes;
    copy.before = std::exchange(front.tail, nullptr);
    copy.behind = std::exchange(back.head, nullptr);
    copy.head = copy.before ? std::exchange(front.head, nullptr) : copy.from;
    copy.tail = copy.behind ? std::exchange(back.tail, nullptr) : copy.to;
    if (copy.before) copy.before->next = copy.from;
    if (copy.behind) copy.behind->prev = copy.to;
    image->set_eviction_meta(object->eviction_meta());
    result = owned.release();
    return true;
} catch (const std::bad_alloc&) {
    return false;
}

namespace {
// The outermost chain node of this version's range leaves the range.
void leave_out(ListVal& list, bool left) {
    ListNode* node = left ? list.from : list.to;
    list.left_out += node_bytes(*node);
    list.node_allocation_bytes -= node_bytes(*node);
    if (list.from == list.to) {
        list.from = list.to = nullptr;
        // Its own nodes on the other side are the list now, linked among themselves.
        (left ? list.head : list.tail) = left ? list.behind : list.before;
        if (!list.head || !list.tail) list.head = list.tail = nullptr;
        if (ListNode* edge = left ? list.behind : list.before)
            (left ? edge->prev : edge->next) = nullptr;
        list.before = list.behind = nullptr;
    } else if (left) {
        list.head = list.from = node->next;
    } else {
        list.tail = list.to = node->prev;
    }
}
// A node of its own at one end.
void put_node(ListVal& list, ListNode* fresh, bool left) {
    list.node_allocation_bytes += node_bytes(*fresh);
    ListNode*& end = left ? list.head : list.tail;
    ListNode* neighbour = end;
    (left ? fresh->next : fresh->prev) = neighbour;
    if (!neighbour) {
        list.head = list.tail = fresh;
        return;
    }
    if (neighbour == (left ? list.from : list.to))
        (left ? list.before : list.behind) = fresh;
    else
        (left ? neighbour->prev : neighbour->next) = fresh;
    end = fresh;
}
}  // namespace

// Called only on the unlinked image, whose own nodes nobody else sees. A chain node
// that gains or loses an element is replaced by a copy. An extra node beside a full
// one needs no copy of that, even for an oversized element.
bool xshard_finish_list_candidate(KvObj* object, const CompactLimit& limit, bool push, bool left,
                                  Slice text) try {
    auto& list = *CollectionRef(object).external_as<ListVal>();
    if (push && list.entries() == UINT32_MAX) return false;
    ListNode* edge = left ? list.head : list.tail;
    const bool owns = list.owns(edge), room = push && node_can_insert(edge, text, limit);
    if (owns && (room || !push)) {
        const size_t was = edge->values.capacity_bytes();
        if (push ? !(left ? edge->values.prepend(text) : edge->values.append(text))
                 : !(left ? edge->values.pop_front() : edge->values.pop_back()))
            return false;
        list.node_allocation_bytes += edge->values.capacity_bytes() - was;
        if (edge->values.empty()) {  // it was a node of one element: the next one is the edge
            list.node_allocation_bytes -= node_bytes(*edge);
            ListNode*& next_own = left ? list.before : list.behind;
            ListNode* inner = left ? edge->next : edge->prev;
            (left ? list.head : list.tail) = inner;
            if (next_own == edge)
                next_own = nullptr;
            else if (inner)
                (left ? inner->prev : inner->next) = nullptr;
            if (!inner) list.head = list.tail = nullptr;
            delete edge;
        }
    } else {
        std::unique_ptr<ListNode> fresh;
        if (push || edge->values.size() > 1) {
            fresh = std::make_unique<ListNode>();
            if (room || !push) fresh->values = edge->values;
            if (push ? !(left ? fresh->values.prepend(text) : fresh->values.append(text))
                     : !(left ? fresh->values.pop_front() : fresh->values.pop_back()))
                return false;
        }
        if (room || !push) leave_out(list, left);
        if (fresh) put_node(list, fresh.release(), left);
    }
    using Block = std::_Sp_counted_ptr_inplace<ListVal::Chain, std::allocator<void>,
                                               __gnu_cxx::__default_lock_policy>;
    const auto charge = list.node_allocation_bytes + good_size(sizeof(Block)) + list.left_out;
    if (push)
        list.note_expanded_insert(text.n, charge);
    else
        list.note_expanded_delete(text.n, charge);
    // A pop that crosses the shrink threshold should expose the same
    // encoding as LPOP. The last pack may still belong to an older version,
    // so take a private copy in that case.
    if (!push && list.head == list.tail && list.entries() <= limit.max_entries / 2 &&
        list.head->values.listpack_bytes() <= limit.max_value / 2) {
        Compact packed = list.owns(list.head) ? std::move(list.head->values) : list.head->values;
        list.leave_chain();
        static_cast<CompactValue&>(list) = CompactValue{};
        list.replace_compact(std::move(packed));
    }
    return true;
} catch (const std::bad_alloc&) {
    return false;
}

// Same-key rotation has no second owner. The element goes in at its new end
// before it leaves the other one: only the first can fail. For a list outside
// its key's object.
XshardElementResult xshard_rotate_list(Shard& shard, KvObj* object, bool from_left, bool to_left,
                                       std::string& moved) try {
    if (!list_writable(shard, object)) return XshardElementResult::Oom;
    const auto result = xshard_peek_list(object, from_left, moved);
    if (result != XshardElementResult::Ok) return result;
    CollectionRef list(object);
    if (from_left == to_left || list.entries() == 1) return XshardElementResult::Ok;
    auto& live = *list.external_as<ListVal>();
    const bool packed = live.encoding() == CollectionEncoding::Compact;
    const auto* source = from_left ? live.head : live.tail;
    const size_t leaves = !packed && source->values.size() == 1
                              ? good_size(sizeof(ListNode)) + source->values.capacity_bytes()
                              : 0;
    ObjectSizeTracker tracker(shard.store(), object);
    const auto pushed = push_elements(
        &shard.store(), object, to_left, 1, [&](uint32_t) { return Slice(moved); }, packed,
        shard.type_limits().list, leaves);
    if (pushed != XshardElementResult::Ok) return pushed;
    uint32_t n;
    if (packed) {
        if (!(from_left ? live.pop_front(&n) : live.pop_back(&n))) std::abort();
    } else {
        if (!expanded_pop(live, from_left, n)) std::abort();
        live.note_expanded_delete(n, live.node_allocation_bytes);
    }
    return XshardElementResult::Ok;
} catch (const std::bad_alloc&) {
    return XshardElementResult::Oom;
}

XshardElementResult xshard_peek_list(KvObj* object, bool left, std::string& element) {
    element.clear();
    if (!object) return XshardElementResult::Missing;
    if (static_cast<Type>(object->type) != Type::List) return XshardElementResult::WrongType;
    CollectionRef list = list_value(object);
    if (!list.entries()) return XshardElementResult::Missing;
    Compact::Entry edge;
    const bool found = list.encoding() == CollectionEncoding::Compact
                           ? (left ? list.compact().first(edge) : list.compact().last(edge))
                           : expanded_edge(*list.external_as<ListVal>(), left, edge);
    if (!found) return XshardElementResult::Missing;
    try {
        element.assign(edge.value.p, edge.value.n);
    } catch (const std::bad_alloc&) {
        return XshardElementResult::Oom;
    }
    return XshardElementResult::Ok;
}

namespace {

template <bool kNotify>
XshardElementResult xshard_externalize_list(Shard& shard, Slice key, uint64_t hash,
                                            KvObj*& object) {
    CollectionRef source(object);
    if (!source.is_embedded()) return XshardElementResult::Ok;
    auto* value = new (std::nothrow) ListVal;
    if (!value) return XshardElementResult::Oom;
    for (const Compact::Entry& entry : source.compact()) {
        if (!value->append(entry.value)) {
            delete value;
            return XshardElementResult::Oom;
        }
    }
    KvObj* replacement =
        kvobj_new_list(key, value, shard.store().deadline(hash, object), object->has_ttl_slot());
    if (!replacement) {
        delete value;
        return XshardElementResult::Oom;
    }
    replacement->set_eviction_meta(shard.store().eviction_score(object));
    const FlatStore::InsertResult inserted = shard.store_insert<kNotify>(hash, replacement);
    if (inserted != FlatStore::InsertResult::Inserted) {
        kvobj_free(replacement);
        return inserted == FlatStore::InsertResult::MaxmemoryOom
                   ? XshardElementResult::Maxmemory
                   : XshardElementResult::InsertFailed;
    }
    object = replacement;
    return XshardElementResult::Ok;
}

template <bool kNotify>
XshardElementResult xshard_remove_list_element_impl(Shard& shard, Slice key, uint64_t hash,
                                                    bool left, Slice expected) {
    KvObj* object = shard.store_find<kNotify>(hash, key);
    if (!object) return XshardElementResult::Missing;
    if (static_cast<Type>(object->type) != Type::List) return XshardElementResult::WrongType;
    if (!list_writable(shard, object)) return XshardElementResult::Oom;
    CollectionRef list = list_value(object);
    if (!list.entries()) return XshardElementResult::Missing;

    Compact::Entry edge;
    const bool found_edge = list.encoding() == CollectionEncoding::Compact
                                ? (left ? list.compact().first(edge) : list.compact().last(edge))
                                : expanded_edge(*list.external_as<ListVal>(), left, edge);
    if (!found_edge) return XshardElementResult::Missing;

    if (edge.value == expected) {
        ObjectSizeTracker size_tracker(shard.store(), object);
        uint32_t payload = 0;
        if (list.encoding() == CollectionEncoding::Compact) {
            if (left)
                list.pop_front(&payload);
            else
                list.pop_back(&payload);
        } else {
            ListVal* expanded = list.external_as<ListVal>();
            expanded_pop(*expanded, left, payload);
            expanded->note_expanded_delete(payload, expanded->node_allocation_bytes);
        }
        demote_shrunk_list(list, shard.type_limits().list);
        if (!list.entries()) {
            size_tracker.finish();
            shard.store_erase<kNotify>(hash, key);
        }
        return XshardElementResult::Ok;
    }

    // A write to the selected edge landed between hops. Preserve it and remove the closest
    // occurrence of the element hop one actually selected. This slow fallback is concurrency-only;
    // the uncontended mover remains one edge read and one edge pop.
    uint32_t matches = 0;
    if (!left) {
        for (ListCursor cur = ListCursor::edge(list, false); cur.valid(); cur.next()) {
            Compact::Entry entry;
            if (!cur.get(entry)) return XshardElementResult::Oom;
            matches += entry.value == expected;
        }
        if (!matches) return XshardElementResult::Missing;
    }
    uint32_t seen = 0;
    uint32_t removed_payload = 0;
    bool removed = false;
    Compact compact;
    ListVal staging;
    for (ListCursor cur = ListCursor::edge(list, false); cur.valid(); cur.next()) {
        Compact::Entry entry;
        if (!cur.get(entry)) return XshardElementResult::Oom;
        bool take = false;
        if (entry.value == expected) {
            seen++;
            take = left ? !removed : seen == matches;
        }
        if (take) {
            removed = true;
            removed_payload = entry.value.n;
            continue;
        }
        const bool ok = list.encoding() == CollectionEncoding::Compact
                            ? compact.append(entry.value)
                            : expanded_push(staging, entry.value, false, shard.type_limits().list);
        if (!ok) return XshardElementResult::Oom;
    }
    if (!removed) return XshardElementResult::Missing;

    ObjectSizeTracker size_tracker(shard.store(), object);
    if (list.encoding() == CollectionEncoding::Compact) {
        if (!list.replace_compact(std::move(compact))) return XshardElementResult::Oom;
    } else {
        ListVal* expanded = list.external_as<ListVal>();
        adopt_nodes(*expanded, staging);
        expanded->note_expanded_delete(removed_payload, expanded->node_allocation_bytes);
    }
    demote_shrunk_list(list, shard.type_limits().list);
    if (!list.entries()) {
        size_tracker.finish();
        shard.store_erase<kNotify>(hash, key);
    }
    return XshardElementResult::Ok;
}

template <bool kNotify>
XshardElementResult xshard_push_list_element_impl(Shard& shard, Slice key, uint64_t hash, bool left,
                                                  Slice element) {
    KvObj* object = shard.store_find<kNotify>(hash, key);
    if (object && static_cast<Type>(object->type) != Type::List)
        return XshardElementResult::WrongType;
    if (!list_writable(shard, object)) return XshardElementResult::Oom;

    if (!object) {
        auto* list = new (std::nothrow) ListVal;
        if (!list) return XshardElementResult::Oom;
        if (list->list_fits(shard.type_limits().list, 1, 7 + uint64_t{element.n})) {
            if (!list->append(element)) {
                delete list;
                return XshardElementResult::Oom;
            }
        } else {
            if (!expanded_push(*list, element, left, shard.type_limits().list)) {
                delete list;
                return XshardElementResult::Oom;
            }
            const uint64_t allocation = list->node_allocation_bytes;
            list->promote(CollectionEncoding::Deque, allocation);
            list->note_expanded_insert(element.n, allocation);
        }
        KvObj* fresh = kvobj_adopt_list(key, list);
        if (!fresh) {
            delete list;
            return XshardElementResult::Oom;
        }
        const FlatStore::InsertResult inserted = shard.store_insert<kNotify>(hash, fresh);
        if (inserted != FlatStore::InsertResult::Inserted) {
            kvobj_free(fresh);
            return inserted == FlatStore::InsertResult::MaxmemoryOom
                       ? XshardElementResult::Maxmemory
                       : XshardElementResult::InsertFailed;
        }
        if (shard.has_blocking_waiters()) blocking_publish_key(shard, hash, key.p, key.n, key.ns);
        return XshardElementResult::Ok;
    }

    CollectionRef before = list_value(object);
    const uint64_t resulting_encoded =
        before.compact().encoded_bytes() + Compact::entry_encoded_size(element.n);
    if (before.is_embedded() && (!before.embedded_bytes_fit(resulting_encoded) ||
                                 !list_takes(before, 1, element.n, shard.type_limits().list))) {
        const XshardElementResult converted =
            xshard_externalize_list<kNotify>(shard, key, hash, object);
        if (converted != XshardElementResult::Ok) return converted;
    }

    CollectionRef list = list_value(object);
    if (list.entries() == std::numeric_limits<uint32_t>::max()) return XshardElementResult::Oom;
    ObjectSizeTracker size_tracker(shard.store(), object);
    if (list.is_embedded()) {
        if (!(left ? list.prepend(element) : list.append(element))) return XshardElementResult::Oom;
    } else {
        const auto pushed = push_elements(
            nullptr, object, left, 1, [&](uint32_t) { return element; },
            list_takes(list, 1, element.n, shard.type_limits().list), shard.type_limits().list);
        if (pushed != XshardElementResult::Ok) return pushed;
    }
    if (shard.has_blocking_waiters()) blocking_publish_key(shard, hash, key.p, key.n, key.ns);
    return XshardElementResult::Ok;
}

}  // namespace

XshardElementResult xshard_remove_list_element(Shard& shard, Slice key, uint64_t hash, bool left,
                                               Slice expected) {
    return shard.notify_carrier()
               ? xshard_remove_list_element_impl<true>(shard, key, hash, left, expected)
               : xshard_remove_list_element_impl<false>(shard, key, hash, left, expected);
}

XshardElementResult xshard_push_list_element(Shard& shard, Slice key, uint64_t hash, bool left,
                                             Slice element) {
    return shard.notify_carrier()
               ? xshard_push_list_element_impl<true>(shard, key, hash, left, element)
               : xshard_push_list_element_impl<false>(shard, key, hash, left, element);
}

namespace {

// Logical list payload: per element [u32 len][bytes], front to back, encoding byte 0.  Retain
// the current node so that chunk boundaries never require a seek from either end.
SnapshotHookStatus list_snapshot_begin(const KvObj& object, SnapshotSaveCursor& cursor,
                                       uint8_t& encoding) {
    if (static_cast<Type>(object.type) != Type::List) return SnapshotHookStatus::Corrupt;
    cursor = {};
    cursor.object = &object;
    encoding = 0;
    CollectionRef list = list_value(const_cast<KvObj*>(&object));
    cursor.total = 4ull * list.entries() + list.payload_bytes();
    return SnapshotHookStatus::Ok;
}

SnapshotHookStatus list_snapshot_read(SnapshotSaveCursor& cursor, uint8_t* destination,
                                      size_t capacity, size_t& written) {
    written = 0;
    if (!cursor.object) return SnapshotHookStatus::Corrupt;
    CollectionRef list = list_value(const_cast<KvObj*>(cursor.object));
    SnapshotElementEmitter e{destination, capacity};
    e.next(cursor.resume);
    auto* node = static_cast<const ListNode*>(cursor.node);
    if (!node && list.encoding() != CollectionEncoding::Compact)
        node = list.external_as<ListVal>()->head;
    while (e.out < capacity) {
        const auto pack = node ? CompactView(const_cast<Compact*>(&node->values)) : list.compact();
        if (cursor.index == pack.size()) {
            if (!node) break;
            node = list.external_as<ListVal>()->next(node);
            if (!node) break;
            cursor.logical = cursor.index = 0;
            continue;
        }
        Compact::Entry entry;
        if (!pack.at_known_offset(cursor.logical, cursor.index, entry))
            return SnapshotHookStatus::Corrupt;
        if (!e.put_u32(entry.value.n) || !e.put(entry.value.p, entry.value.n)) break;
        cursor.logical += entry.span;
        ++cursor.index;
        e.next(0);
    }
    cursor.node = node;
    return e.finish(cursor, written);
}

SnapshotHookStatus list_snapshot_load(Slice key, uint8_t encoding, int64_t expire_at_ms,
                                      Slice payload, const TypeLimits& limits, int64_t,
                                      KvObj*& result) {
    result = nullptr;
    if (encoding != 0 || !payload.n) return SnapshotHookStatus::Corrupt;
    auto* list = new (std::nothrow) ListVal;
    if (!list) return SnapshotHookStatus::Oom;
    // First pass: count and validate. Redis loads a list and then asks for the size of its listpack.
    const uint8_t* p = reinterpret_cast<const uint8_t*>(payload.p);
    uint64_t left = payload.n, count = 0, bytes = 7;
    while (left) {
        if (left < 4) {
            delete list;
            return SnapshotHookStatus::Corrupt;
        }
        const uint32_t len = snapshot_get_u32(p);
        if (left - 4 < len) {
            delete list;
            return SnapshotHookStatus::Corrupt;
        }
        count++;
        bytes += Compact::listpack_entry_bytes(Slice(reinterpret_cast<const char*>(p) + 4, len));
        p += 4ull + len;
        left -= 4ull + len;
    }
    const bool compact = list->list_fits(limits.list, static_cast<uint32_t>(count), bytes);
    p = reinterpret_cast<const uint8_t*>(payload.p);
    left = payload.n;
    while (left) {
        const uint32_t len = snapshot_get_u32(p);
        const Slice value(reinterpret_cast<const char*>(p) + 4, len);
        p += 4ull + len;
        left -= 4ull + len;
        const bool ok =
            compact ? list->append(value) : expanded_push(*list, value, false, limits.list);
        if (!ok) {
            delete list;
            return SnapshotHookStatus::Oom;
        }
    }
    if (!compact) {
        const uint64_t allocation = list->node_allocation_bytes;
        list->promote(CollectionEncoding::Deque, allocation);
        p = reinterpret_cast<const uint8_t*>(payload.p);
        left = payload.n;
        while (left) {
            const uint32_t len = snapshot_get_u32(p);
            list->note_expanded_insert(len, allocation);
            p += 4ull + len;
            left -= 4ull + len;
        }
    }
    result = kvobj_adopt_list(key, list, expire_at_ms);
    if (!result) {
        delete list;
        return SnapshotHookStatus::Oom;
    }
    return SnapshotHookStatus::Ok;
}

}  // namespace

SnapshotTypeHooks list_snapshot_hooks() {
    return {list_snapshot_begin, list_snapshot_read, list_snapshot_load};
}

CommandTable list_command_table() { return {kTable, sizeof(kTable) / sizeof(kTable[0])}; }

}  // namespace tomo
