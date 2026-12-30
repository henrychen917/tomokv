#pragma once

#include "../core/shard.h"
#include "../exec/op.h"
#include "../net/resp.h"
#include <memory>

namespace tomo {
void reply_maxmemory_oom(Op& op);

// A fallible sequence edits a private value. Keep the original header, TTL,
// representation and charge untouched until the last element succeeds.
class CollectionEdit {
    std::unique_ptr<KvObj, decltype(&kvobj_free)> candidate_{nullptr, kvobj_free};
    bool embedded_ = false;

public:
    KvObj* tracked(KvObj* object) const { return candidate_ ? nullptr : object; }

    // The final representation is known to stay embedded. Copy the live
    // bytes (including any used allocator slack) directly into the new block.
    void stage_embedded(KvObj*& object, uint32_t peak) {
        const auto used = embedded_compact(object)->encoded_bytes();
        const auto tail = sizeof(EmbeddedCompact) + std::max(used, peak);
        const auto prefix = object->val_ptr() - reinterpret_cast<char*>(object);
        auto* image = static_cast<KvObj*>(alloc_raw(good_size(prefix + tail)));
        if (!image) throw std::bad_alloc();
        kvobj_init_header(image, object->key(), object->type, object->enc, tail,
                          object->has_ttl_slot());
        image->set_eviction_meta(object->eviction_meta());
        if (object->has_ttl_slot()) image->set_expire_at_ms(object->expire_at_ms());
        std::memcpy(image->key_ptr(), object->key_ptr(),
                    object->key().n + sizeof(EmbeddedCompact) + used);
        candidate_.reset(image);
        object = image;
    }

    template <class Value, class Copy>
    void stage(KvObj*& object, Copy copy) {
        CollectionRef source(object);
        embedded_ = source.is_embedded();
        auto next = std::make_unique<Value>();
        if (embedded_) {
            for (const auto& entry : source.compact())
                if (!next->append(entry.value)) throw std::bad_alloc();
        } else {
            static_cast<CompactValue&>(*next) = *source.external_as<Value>();
        }
        copy(source, *next);
        candidate_.reset(kvobj_new_typeval(object->key(), static_cast<Type>(object->type),
            next.get(), sizeof(Value), object->expire_at_ms(), true, object->has_ttl_slot()));
        if (!candidate_) throw std::bad_alloc();
        next.release();
        candidate_->set_eviction_meta(object->eviction_meta());
        object = candidate_.get();
    }

    template <bool kNotify>
    bool commit(Shard& shard, Op& op) {
        if (!candidate_) return true;
        auto* data = embedded_ ? static_cast<CompactValue*>(candidate_->external_ptr()) : nullptr;
        if (embedded_ && data->encoding() == CollectionEncoding::Compact &&
            data->compact().encoded_bytes() <= kCollectionEmbedMax) {
            uint64_t first = 0, second = 0;
            if (candidate_->is_type(Type::Hash)) {
                auto* h = static_cast<HashVal*>(data);
                first = h->compact_payload_bytes;
                second = h->random_state;
            } else if (candidate_->is_type(Type::Set)) {
                first = pack_embedded_set_metadata(*static_cast<SetVal*>(data));
            }
            auto* compact = kvobj_new_embedded_typeval(candidate_->key(),
                static_cast<Type>(candidate_->type), data->compact(), first, second,
                candidate_->expire_at_ms(), candidate_->has_ttl_slot());
            if (!compact) throw std::bad_alloc();
            compact->set_eviction_meta(candidate_->eviction_meta());
            candidate_.reset(compact);
        }
        const auto result = shard.store_insert<kNotify>(op.hash, candidate_.get());
        if (result == FlatStore::InsertResult::Inserted) {
            KvObj* object = candidate_.release();
            if (__builtin_expect(table_change_started != nullptr, false))
                shard.store().note_table_change(object);
            return true;
        }
        if (result == FlatStore::InsertResult::MaxmemoryOom)
            reply_maxmemory_oom(op);
        else
            reply_err(op.sink(), "ERR keyspace insert failed");
        return false;
    }
};
}  // namespace tomo
