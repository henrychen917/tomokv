// Owner-only admission and immutable snapshot construction. No hash body escapes
// this translation unit; neither allocation failure nor a refusal changes the reply.
#include "t_hash_readlocal.h"
#include "long_reply.h"
#include "pinned_read.h"
#include "t_hash_ttl.h"
#include "../core/shard.h"
#include "../exec/op.h"
#include "../net/resp.h"
#include <algorithm>
#include <optional>
#include <utility>

namespace tomo {
void read_local_hash_reply(Op& op, const HashReadView* view) {
    const char* name = op.spec->name;
    const uint32_t entries = view ? view->entries : 0;
    if (!std::strcmp(name, "HGETALL")) {
        reply_map_header(op.sink(), entries, op.resp3());
        if (view) append_lines(op, view->items(), view->items_bytes);
    } else if (!std::strcmp(name, "HKEYS") || !std::strcmp(name, "HVALS")) {
        const bool fields = name[1] == 'K';
        reply_array_header(op.sink(), entries);
        for (uint32_t i = 0; i < entries; ++i) {
            const auto& item = view->index()[i];
            op.sink().append(view->items() + (fields ? item.field_item : item.value_item),
                            HashReadView::bulk_bytes(fields ? item.field_len : item.value_len));
        }
    } else if (!std::strcmp(name, "HLEN")) {
        reply_int(op.sink(), entries);
    } else if (!std::strcmp(name, "HMGET")) {
        reply_array_header(op.sink(), op.argc() - 2);
        for (uint32_t arg = 2; arg < op.argc(); ++arg) {
            const auto* item = view ? view->find(op.arg(arg)) : nullptr;
            if (item)
                op.sink().append(view->items() + item->value_item, HashReadView::bulk_bytes(item->value_len));
            else
                reply_null(op.sink(), op.resp3());
        }
    } else {
        const auto* item = view ? view->find(op.arg(2)) : nullptr;
        if (!std::strcmp(name, "HEXISTS"))
            reply_int(op.sink(), item ? 1 : 0);
        else if (!std::strcmp(name, "HSTRLEN"))
            reply_int(op.sink(), item ? item->value_len : 0);
        else if (!std::strcmp(name, "HGET")) {
            if (item)
                op.sink().append(view->items() + item->value_item, HashReadView::bulk_bytes(item->value_len));
            else
                reply_null(op.sink(), op.resp3());
        } else {
            // Registry validation admits exactly the eight supported view
            // readers; reaching this arm is a corrupt internal CommandSpec.
            std::abort();
        }
    }
}

bool read_local_hash_fits(const Op& op, const HashReadView& view) {
    constexpr uint64_t kMost = HashReadView::kOneGo;
    const uint64_t lines = slices::lines(view.items_bytes);
    if (lines + view.entries + op.argc() <= kMost) [[likely]] return true;
    const char* name = op.spec->name;
    if (!std::strcmp(name, "HGETALL")) return lines <= kMost;
    if (!std::strcmp(name, "HKEYS") || !std::strcmp(name, "HVALS")) return std::max<uint64_t>(lines, view.entries) <= kMost;
    uint64_t some = op.argc();
    if (!std::strcmp(name, "HGET") || !std::strcmp(name, "HMGET"))
        for (uint32_t arg = 2; arg < op.argc() && some <= kMost; ++arg)
            if (const auto* item = view.find(op.arg(arg))) some += slices::lines(item->value_len);
    return some <= kMost;
}

namespace {
// Even the shortest reply moves a cache line.
constexpr uint64_t kLeastSent = 64;
constexpr uint64_t kMostNeed = (uint64_t{1} << 31) - 1;

// The build did not happen for a reason that lies in the hash itself. Asking again costs work, so
// wait until twice as many bytes were sent for it as the last time. A hash that stays as it is gets
// asked about a few more times, not on every read; one that changes waits for no more than it was
// already read.
void refuse(HashViewCache& cache, HashViewCache::Candidate& note, HashViewCounter why, uint64_t cost) {
    cache.count(why);
    note.need = static_cast<uint32_t>(std::min(kMostNeed, 2 * std::max({cost, uint64_t{note.need}, kLeastSent})));
    note.credit = 0;
}

// A view that is being filled. What takes longer than one go is spread over the reads that the owner answers.
// Then the rows come from a version of the hash; a write drops the draft, so what is published in the end is the
// hash as it stands.
struct Draft final : HashViewDraft {
    HashViewCache::Grant grant;
    HashReadView* view = nullptr;
    PinnedReadPtr rows;
    char *cursor = nullptr, *end = nullptr;
    uint32_t next = 0, looks = 0;
    bool valid = true;

    Draft(HashViewCache& cache, uint64_t h, const KvObj* object) : HashViewDraft(h, object), grant{cache, h, 0} {}
    ~Draft() override {
        if (!view) return;
        free_sized(view, view->allocation);
        grant.give_back();
    }
    void open(void* memory, uint32_t entries, uint32_t allocation, uint64_t items) {
        view = new (memory) HashReadView;
        view->source = source;
        view->key_hash = hash;
        view->entries = entries;
        view->allocation = allocation;
        std::memset(view->table(), 0, HashReadView::table_size(entries) * sizeof(uint32_t));
        cursor = view->items();
        end = cursor + items;
    }
    uint32_t bulk(Slice text) {
        const auto at = static_cast<uint32_t>(cursor - view->items());
        if (!valid || uint64_t{HashReadView::bulk_bytes(text.n)} > static_cast<uint64_t>(end - cursor)) {
            valid = false;
            return at;
        }
        *cursor++ = '$';
        cursor += u64_to_dec(cursor, text.n);
        *cursor++ = '\r'; *cursor++ = '\n';
        std::memcpy(cursor, text.p, text.n);
        cursor += text.n;
        *cursor++ = '\r'; *cursor++ = '\n';
        return at;
    }
    void row(Slice field, Slice value) {
        if (next == view->entries) { valid = false; return; }
        auto& item = view->index()[next];
        item.field_item = bulk(field);
        item.value_item = bulk(value);
        item.field_len = field.n;
        item.value_len = value.n;
        if (valid) view->enter(next++, field);
    }
};

// At most what `entries` fields and their values take in the image that have `payload` bytes together: a
// length has no more digits than one more than their average has (the logarithm of an average is not less
// than the average of the logarithms).
uint64_t most_items(uint32_t entries, uint64_t payload) {
    const uint64_t strings = uint64_t{entries} * 2;
    return payload + strings * (HashReadView::bulk_bytes(0) + HashReadView::bulk_header_bytes(
                                                                  static_cast<uint32_t>(payload / strings + 1)) - 4 + 1);
}
// How many of the `entries` rows, `bytes` in the image, a read may add to a view. What fits into a piece, as much
// as an owner does between two looks: others wait for a short read, and for what it does besides. At least as
// many as are short on any machine. Or as many as it has just answered itself, in one step (HKEYS writes half of
// a row). A read in slices adds its rows as it goes (read_local_hash_beside).
uint32_t one_go(slices::Kind kind, uint64_t written, uint32_t entries, uint64_t bytes) {
    static constexpr auto kShort = slices::unmeasured();
    const auto& target = slices::targets[kind];
    const uint64_t piece = target.previous && slices::piece ? target.issue(entries, slices::piece) : 0;
    return static_cast<uint32_t>(
        std::min<uint64_t>(std::max({piece, uint64_t{kShort[kind].units}, 2 * written * entries / bytes}), entries));
}

bool unsafe(FlatStore& store, uint64_t hash, Slice key) {
#ifndef TOMO_RLHASH_FAULT_UNSAFE_BUILD
    return store.foreign_read_key_unsafe(hash) || store.atomic_has_record(hash, key);
#else
    (void)store; (void)hash; (void)key;
    return false;
#endif
}

void publish(FlatStore& store, HashViewCache& cache, Draft& draft) {
    draft.view->items_bytes = static_cast<uint32_t>(draft.cursor - draft.view->items());
    store.hash_view_publish(draft.grant, std::exchange(draft.view, nullptr));
    cache.count(HashViewCounter::Built);
}

// The build that is under way goes on by so many rows. It is paid for.
void advance(FlatStore& store, HashViewCache& cache, uint32_t rows) {
    auto& draft = static_cast<Draft&>(*cache.draft);
    if (const uint32_t left = draft.view->entries - draft.next)
        draft.rows->next(std::min(rows, left), [&](const PinnedRow& row) { draft.row(row.name, row.value); });
    if (!draft.valid) {
        cache.count(HashViewCounter::RefusedUnsafe);
    } else {
        if (draft.next < draft.view->entries) return;
        const Slice key = draft.source->key();
        if (unsafe(store, draft.hash, key)) {
            // It is over when the transaction is. But others wait for this place: a gather of looks, no more.
            cache.count(HashViewCounter::RefusedUnsafe);
            if (++draft.looks < rounds::width) return;
        } else if (store.find_no_touch(draft.hash, key) == draft.source &&
                   // Its bytes are reserved, but the places on its line may all be in use by now.
                   store.hash_view_make_room(cache, draft.hash, 0, draft.view->allocation)) {
            publish(store, cache, draft);
        }
    }
    cache.draft.reset();
}
void advance_by_read(FlatStore& store, HashViewCache& cache, uint64_t written) {
    const auto& draft = static_cast<const Draft&>(*cache.draft);
    advance(store, cache, one_go(draft.rows->reply_kind(), written, draft.view->entries,
                                 static_cast<uint64_t>(draft.end - draft.view->items())));
}

void build_view(FlatStore& store, HashViewCache& cache, HashViewCache::Candidate& note,
                uint64_t hash, Slice key, uint64_t written) {
    // One at a time. Whoever is due next first helps to finish the one that stands there.
    if (cache.draft) return advance_by_read(store, cache, written);
    // Not a property of the hash: it is over when the transaction is, and asking costs two lookups.
    // So the note stays as it is, and the next read asks again.
    if (unsafe(store, hash, key)) return cache.count(HashViewCounter::RefusedUnsafe);
    KvObj* object = store.find_no_touch(hash, key);
    if (!object || !object->is_type(Type::Hash)) return;
    auto** ttl = hash_ttl_slot(object);
    if (ttl && *ttl) return refuse(cache, note, HashViewCounter::RefusedTtl, 0);
    uint32_t entries = hash_ttl_field_count(object);
#ifdef TOMO_RLHASH_TEST
    if (hash_view_test_entries >= 0) entries = static_cast<uint32_t>(hash_view_test_entries);
#endif
    // The shortest a field and its value can be in the image, so that the number of fields alone
    // settles two questions: a hash that cannot fit is never walked, and a walk is paid for.
    const uint64_t least = uint64_t{entries} * 2 * HashReadView::bulk_bytes(0);
    const uint64_t before = HashReadView::bytes_before_items(entries);
    if (entries > HashReadView::kMostFields || before + least > cache.limit)
        return refuse(cache, note, HashViewCounter::RefusedCap, 0);
    if (note.credit < least) {
        note.need = static_cast<uint32_t>(least);
        return;
    }
    // One go is measured by a walk first, and takes exactly what it needs.
    const uint64_t payload = CollectionRef(object).payload_bytes(), most = most_items(entries, payload);
    const bool whole = entries <= one_go(slices::sized(slices::Hash, payload, entries), written, entries, most);
    struct Size {
        uint64_t bytes = 0;
        uint32_t count = 0;
    } size;
    if (whole) {
        hash_read_visit(object, 0, 0, &size, [](void* context, Slice field, Slice value) {
            auto& s = *static_cast<Size*>(context);
            ++s.count;
            s.bytes += uint64_t{HashReadView::bulk_bytes(field.n)} + HashReadView::bulk_bytes(value.n);
        });
    } else {
        size = {most, hash_ttl_field_count(object)};
    }
    if (size.count != entries) return refuse(cache, note, HashViewCounter::RefusedUnsafe, size.bytes);
#ifdef TOMO_RLHASH_TEST
    size.bytes += hash_view_test_extra_bytes;
#endif
    const uint64_t request = before + size.bytes;
    if (request > cache.limit) return refuse(cache, note, HashViewCounter::RefusedCap, size.bytes);
    const uint32_t allocation = static_cast<uint32_t>(good_size(request));
    const uint64_t price = store.hash_view_full(cache, allocation) ? cache.price_when_full(size.bytes) : size.bytes;
    note.need = static_cast<uint32_t>(std::min(kMostNeed, price));
    if (note.credit < note.need) return;
    // Paid. Whatever comes of it, the next build has to be paid for again.
    const uint32_t paid = std::exchange(note.credit, 0);
    if (!store.hash_view_make_room(cache, hash, allocation, paid)) return;
    std::optional<Draft> here;
    std::unique_ptr<HashViewDraft> longer;
    if (!whole) longer.reset(new (std::nothrow) Draft(cache, hash, object));
    Draft* const draft = whole ? &here.emplace(cache, hash, object) : static_cast<Draft*>(longer.get());
    if (draft && !store.hash_view_reserve(draft->grant, allocation)) return;
    void* memory = nullptr;
#ifdef TOMO_RLHASH_TEST
    if (hash_view_fail_allocations) --hash_view_fail_allocations;
    else
#endif
    if (draft) memory = alloc_raw(allocation);
    if (memory) draft->open(memory, entries, allocation, size.bytes);
    if (memory && !whole) draft->rows = pin_hash(object);
    if (!memory || (!whole && !draft->rows)) return cache.count(HashViewCounter::RefusedOom);
    if (!whole) {
        cache.draft = std::move(longer);
        return advance_by_read(store, cache, written);
    }
    hash_read_visit(object, 0, 0, draft, [](void* context, Slice field, Slice value) {
        static_cast<Draft*>(context)->row(field, value);
    });
    if (!draft->valid || draft->cursor != draft->end || draft->next != entries)
        cache.count(HashViewCounter::RefusedUnsafe);
    else
        publish(store, cache, *draft);
}
}  // namespace

void read_local_hash_prefetch(Shard& shard, const Op& op) {
    const auto& store = shard.store();
    if (!store.read_local_enabled()) return;
    if (const auto* cache = store.hash_view_cache_stats()) cache->prefetch(op.hash);
}

// A view is begun on the owner's second read of a hash, and not before the owner has sent as many
// bytes for it as the build has to copy. So all the building an owner ever does copies no more than
// its replies did, whatever the size of the hashes and however often they are written in between.
// And no read does more of it than one go.
void read_local_hash_read(Shard& shard, Op& op, uint64_t written, uint64_t whole) {
    auto& store = shard.store();
    if (!store.read_local_enabled()) return;  // persistence replay precedes arming
    auto* cache = store.hash_view_cache_owner();
    if (!cache || cache->find(op.hash) != HashViewCache::kNone) return;
    if (cache->draft && cache->draft->hash == op.hash) return advance_by_read(store, *cache, written);
    bool known;
    auto* note = cache->note(op.hash, known, false);
    if (!note) {
        (void)store.hash_view_more_notes(*cache);
        note = cache->note(op.hash, known, true);
    }
    if (!note) return;
    note->credit = static_cast<uint32_t>(
        std::min<uint64_t>(UINT32_MAX, note->credit + std::max({written, whole, kLeastSent})));
    if (known && note->credit >= note->need) build_view(store, *cache, *note, op.hash, op.key(), written);
}

bool read_local_hash_beside(Shard& shard, uint64_t hash, uint32_t rows) {
    auto& store = shard.store();
    auto* cache = store.read_local_enabled() ? store.hash_view_cache_owner() : nullptr;
    if (!cache || !cache->draft || cache->draft->hash != hash) return false;
    advance(store, *cache, rows);
    return true;
}

void read_local_hash_write(Shard& shard, Op& op) {
#ifndef TOMO_RLHASH_FAULT_NO_WRITE_DROP
    auto& store = shard.store();
    if (!store.read_local_enabled()) return;
    auto* cache = store.hash_view_cache_owner();
    if (!cache) return;
    cache->drop_draft(op.hash);
    if (!cache->live.load(std::memory_order_relaxed)) return;
    // The next reads at the owner build a new one. A build here would be for nothing whenever the
    // next command is a write again.
    const uint32_t index = cache->find(op.hash);
    if (index != HashViewCache::kNone) store.hash_view_drop_slot(*cache, index, HashViewDrop::Write);
#else
    (void)shard; (void)op;
#endif
}
}  // namespace tomo
