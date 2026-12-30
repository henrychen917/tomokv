// Compile the alternate SET handlers in their own TU. Reuse the original private option
// parser/helpers without emitting the registry or exported string-family entry points.
#ifdef TOMO_EMBEDFIT_POLICY_ONLY
#include "command.h"
#include "../store/kvobj.h"
#else
#pragma GCC diagnostic ignored "-Wunused-function"
#define TOMO_STRING_NOTIFY_TU 1
#define TOMO_L4_PREBUILD_TU 1
#include "t_string.cc"
#include "notify_scope.h"
#endif

#include "set_prebuild.h"

namespace tomo {
// An unqualified length proves neither the route nor an external encoding.
// This is a size-only query. Dispatch also checks the placement and header.
bool l4prebuild_policy(uint32_t bytes) { return prebuild::supported_size(bytes); }

#ifndef TOMO_EMBEDFIT_POLICY_ONLY
namespace {
// Reuse the existing sidecar lane; never a borrowed reply. The handler detaches before it records an event,
// and an event that comes before the handler takes the lane. IO cleans refused posts; the owner cleans admission/prepare
// errors before publishing Done, so every completed ordinary Op retains the original WB shape.

struct PrebuiltSetValue {
    KvObj* object;
    explicit PrebuiltSetValue(Op& op)
        : object(reinterpret_cast<KvObj*>(const_cast<char*>(op.zc_ptr))) {
        if (!op.has_prebuilt_set()) std::abort();
        op.detach_scatter_state();
    }
    ~PrebuiltSetValue() {
        if (object) kvobj_free(object);
    }

    // KEEPTTL needs the owner's current object. Transfer the external payload to a new HEADER
    // only when its physical TTL reservation differs; never copy the value on the owner.
    bool deadline(int64_t expire, bool reserve) {
        const bool ttl = reserve || expire >= 0;
        if (object->has_ttl_slot() != ttl) {
            const Slice key = object->key();
            const size_t capacity =
                good_size(kvobj_alloc_size(key.identity(), object->vlen, ttl, Enc::Extern));
            auto* replacement = static_cast<KvObj*>(alloc_raw(capacity));
            if (!replacement) return false;
            kvobj_init_header(replacement, key, object->type, object->enc, object->vlen, ttl, 0,
                              object);
            if (ttl) replacement->set_expire_at_ms(expire);
            if (key.n) bytes_copy(replacement->key_ptr(), key.p, key.n);
            replacement->set_external_ptr(object->external_ptr());
            object->flags &= static_cast<uint8_t>(~KvObjFlags::OwnsExtern);
            kvobj_free(object);
            object = replacement;
        } else if (ttl) {
            object->set_expire_at_ms(expire);
        }
        return true;
    }
    template <bool Notify>
    StoreResult install(Shard& sh, uint64_t hash) {
        KvObj* value = object;
        object = nullptr;
        if constexpr (Notify) return map_insert_notify(sh, hash, value);
        return map_insert(sh.store(), hash, value);
    }
};

template <bool notify>
void cmd_set_prebuilt(Shard& sh, Op& op) {
    if (!op.has_prebuilt_set()) {  // an event has taken the place (notify_get_or_create_batch)
        const CommandSpec& set = *g_hot_command_specs.set;
        return (notify ? set.handler_notify : set.handler)(sh, op);
    }
    PrebuiltSetValue value(op);
    NotifyExecutionScope notifications(sh, op, notify);
    if (op.argc() == 3) {
        const StoreResult result = value.install<notify>(sh, op.hash);
        if (result != StoreResult::Stored) {
            reply_store_error(op, result);
            return;
        }
        if constexpr (notify) notify_record(sh, op, NOTIFY_STRING, NotifyEventId::Set, op.key());
        reply_ok(op.sink());
        return;
    }
    SetOptions options;
    if (!parse_set_options(sh, op, options)) return;
    KvObj* old = sh.store_find<notify>(op.hash, op.key());
    if (options.get) {
        auto sink = op.sink();
        if (!obj_type_check(old, Type::String, sink)) return;
        reply_string_bulk(op, old);
    }
    if ((options.nx && old) || (options.xx && !old)) {
        if (!options.get) reply_null(op.sink(), op.resp3());
        return;
    }
    int64_t expire = options.expire_at_ms;
    const bool reserve = options.keep_ttl && old && old->has_ttl_slot();
    if (options.keep_ttl && old) expire = sh.store().deadline(op.hash, old);
    if constexpr (!notify)
        if (expire >= 0 && expire < sh.now_ms()) {
            if (old) sh.store_erase<false>(op.hash, op.key());
            if (!options.get) reply_ok(op.sink());
            return;
        }
    const StoreResult result =
        value.deadline(expire, reserve) ? value.install<notify>(sh, op.hash) : StoreResult::Oom;
    if (result != StoreResult::Stored) {
        reply_store_error(op, result, options.get);
        return;
    }
    if constexpr (notify) {
        notify_record(sh, op, NOTIFY_STRING, NotifyEventId::Set, op.key());
        if (options.expire_kind != ExpireKind::None)
            notify_record(sh, op, NOTIFY_GENERIC, NotifyEventId::Expire, op.key());
    }
    if (!options.get) reply_ok(op.sink());
}
}  // namespace

const CommandSpec* l4prebuild_notify_spec() {
    static const CommandSpec spec = [] {
        CommandSpec copy = *command_notify_variant(g_hot_command_specs.set);
        copy.handler = cmd_set_prebuilt<true>;
        copy.handler_notify = cmd_set_prebuilt<true>;
        return copy;
    }();
    return &spec;
}
#endif  // TOMO_EMBEDFIT_POLICY_ONLY
#ifndef TOMO_EMBEDFIT_POLICY_ONLY
void l4prebuild_prepare_set(Op& op, uint32_t producer, uint32_t owner) {
    // Options may change the physical deadline reservation on the owner.
    if (op.argc() < 3 || !prebuild::eligible(op.key(), op.arg(2), producer, owner, op.argc() != 3))
        return;
    int64_t integer;
    if (parse_i64(op.arg(2), integer)) return;
    // On failure leave the ordinary owner handler and all sidecars intact.
    KvObj* value = kvobj_new_string(op.key(), op.arg(2), -1, false, true);
    if (!value) return;
    static const CommandSpec clean = [] {
        CommandSpec copy = *g_hot_command_specs.set;
        copy.handler = cmd_set_prebuilt<false>;
        // WATCH selects handler_notify on the owner, independently of the IO
        // notification mask. It must consume the same prebuilt value before
        // recording effects; ordinary SET would leave that sidecar attached.
        copy.handler_notify = cmd_set_prebuilt<true>;
        return copy;
    }();
    op.spec = (op.spec->flags & CmdFlags::NotifySelected) ? l4prebuild_notify_spec() : &clean;
    op.attach_prebuilt_set(value);
}

void l4prebuild_discard_set(Op& op) {
    if (!op.has_prebuilt_set()) return;
    PrebuiltSetValue unused(op);
}

#endif  // TOMO_EMBEDFIT_POLICY_ONLY
}  // namespace tomo
