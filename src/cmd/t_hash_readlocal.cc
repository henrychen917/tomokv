// Owner-only admission and immutable snapshot construction. No hash body escapes
// this translation unit; neither allocation failure nor a refusal changes the reply.
#include "t_hash_readlocal.h"
#include "t_hash_ttl.h"
#include "../core/shard.h"
#include "../exec/op.h"
#include "../net/resp.h"

namespace tomo {
void read_local_hash_reply(Op& op, const HashReadView* view) {
    const char* name = op.spec->name;
    const uint32_t entries = view ? view->entries : 0;
    if (!std::strcmp(name, "HGETALL")) {
        reply_map_header(op.sink(), entries, op.resp3());
        if (view) op.sink().append(view->items(), view->items_bytes);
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

namespace {
void build_view(FlatStore& store, HashViewCache& cache, uint64_t hash, Slice key, bool rebuilt) {
#ifndef TOMO_RLHASH_FAULT_UNSAFE_BUILD
    if (store.foreign_read_key_unsafe(hash) || store.atomic_has_record(hash, key)) {
        cache.count(HashViewCounter::RefusedUnsafe);
        return;
    }
#endif
    KvObj* object = store.find_no_touch(hash, key);
    if (!object || !object->is_type(Type::Hash)) return;
    auto** ttl = hash_ttl_slot(object);
    if (ttl && *ttl) {
        cache.count(HashViewCounter::RefusedTtl);
        return;
    }
    uint32_t entries = hash_ttl_field_count(object);
#ifdef TOMO_RLHASH_TEST
    if (hash_view_test_entries >= 0) entries = static_cast<uint32_t>(hash_view_test_entries);
#endif
    if (entries > kHashViewMaxEntries) {
        cache.count(HashViewCounter::RefusedCap);
        return;
    }
    struct Build {
        Slice fields[kHashViewMaxEntries], values[kHashViewMaxEntries];
        uint64_t bytes = 0;
        uint32_t count = 0;
        bool overflow = false;
    } build;
    hash_read_visit(object, 0, 0, &build, [](void* context, Slice field, Slice value) {
        auto& b = *static_cast<Build*>(context);
        if (b.count >= kHashViewMaxEntries) { b.overflow = true; return; }
        b.fields[b.count] = field;
        b.values[b.count++] = value;
        b.bytes += uint64_t{field.n} + value.n + HashReadView::bulk_header_bytes(field.n) +
                   HashReadView::bulk_header_bytes(value.n) + 4;
    });
    if (build.overflow) { cache.count(HashViewCounter::RefusedCap); return; }
    if (build.count != entries) { cache.count(HashViewCounter::RefusedUnsafe); return; }
#ifdef TOMO_RLHASH_TEST
    build.bytes += hash_view_test_extra_bytes;
#endif
    const uint64_t request = sizeof(HashReadView) + entries * sizeof(HashReadView::Index) + build.bytes;
    if (request > kHashViewMaxBytes) {
        cache.count(HashViewCounter::RefusedCap);
        return;
    }
    const uint32_t allocation = static_cast<uint32_t>(good_size(request));
    if (allocation > kHashViewMaxBytes ||
        allocation + cache.bytes.load(std::memory_order_relaxed) > kHashViewStoreBudget ||
        store.hash_view_over_maxmemory()) {
        cache.count(HashViewCounter::RefusedBudget);
        return;
    }
#ifdef TOMO_RLHASH_TEST
    if (hash_view_fail_allocations) {
        --hash_view_fail_allocations;
        cache.count(HashViewCounter::RefusedOom);
        return;
    }
#endif
    void* memory = alloc_raw(allocation);
    if (!memory) {
        cache.count(HashViewCounter::RefusedOom);
        return;
    }
    auto* view = new (memory) HashReadView;
    view->source = object;
    view->key_hash = hash;
    view->entries = entries;
    view->items_bytes = static_cast<uint32_t>(build.bytes);
    view->allocation = allocation;
    char* cursor = view->items();
    char* const end = cursor + view->items_bytes;
    bool valid = true;
    auto bulk = [&](Slice value) {
        const uint32_t offset = static_cast<uint32_t>(cursor - view->items());
        if (!valid || uint64_t{HashReadView::bulk_bytes(value.n)} > static_cast<uint64_t>(end - cursor)) {
            valid = false;
            return offset;
        }
        *cursor++ = '$';
        cursor += u64_to_dec(cursor, value.n);
        *cursor++ = '\r'; *cursor++ = '\n';
        std::memcpy(cursor, value.p, value.n);
        cursor += value.n;
        *cursor++ = '\r'; *cursor++ = '\n';
        return offset;
    };
    for (uint32_t i = 0; i < entries; ++i) {
        auto& item = view->index()[i];
        item.field_item = bulk(build.fields[i]);
        item.value_item = bulk(build.values[i]);
        item.field_len = build.fields[i].n;
        item.value_len = build.values[i].n;
    }
    if (!valid || cursor != end) {
        free_sized(view, allocation);
        cache.count(HashViewCounter::RefusedUnsafe);
        return;
    }
    store.hash_view_publish(cache, view);
    cache.count(rebuilt ? HashViewCounter::Rebuilt : HashViewCounter::Built);
}
}  // namespace

void read_local_hash_read(Shard& shard, Op& op) {
    auto& store = shard.store();
    if (!store.read_local_enabled()) return;  // persistence replay precedes arming
    auto* cache = store.hash_view_cache_owner();
    if (!cache) return;
    const uint32_t index = cache->index(op.hash);
    auto* view = HashViewCache::pointer(cache->slots[index].load(std::memory_order_relaxed));
    if (view && view->key_hash == op.hash) return;
    const uint32_t tag = HashViewCache::candidate_tag(op.hash);
    if (cache->candidate[index] != tag) {
        cache->candidate[index] = tag;
        return;
    }
    if (view) {
        if (view->used.load(std::memory_order_relaxed)) {
            view->used.store(0, std::memory_order_relaxed);
            return;
        }
        store.hash_view_drop_slot(*cache, index, HashViewDrop::Clock);
    }
    build_view(store, *cache, op.hash, op.key(), false);
}

void read_local_hash_write(Shard& shard, Op& op) {
#ifndef TOMO_RLHASH_FAULT_NO_WRITE_DROP
    auto& store = shard.store();
    if (!store.read_local_enabled()) return;
    auto* cache = store.hash_view_cache_owner();
    if (!cache || !cache->live.load(std::memory_order_relaxed)) return;
    const uint32_t index = cache->index(op.hash);
    auto* view = HashViewCache::pointer(cache->slots[index].load(std::memory_order_relaxed));
    if (!view || view->key_hash != op.hash) return;
    const bool hot = view->used.load(std::memory_order_relaxed) != 0;
    store.hash_view_drop_slot(*cache, index, HashViewDrop::Write);
    if (hot) build_view(store, *cache, op.hash, op.key(), true);
#else
    (void)shard; (void)op;
#endif
}
}  // namespace tomo
