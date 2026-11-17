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
#endif

namespace tomo {
// Values at or below the embedding cap must be decided by the owner.
// Prebuild bypasses external in-place overwrite. Lab laptop fast cores, four fused
// threads with private L2s: cycles/op WITHOUT prebuild versus WITH prebuild:
// workload                         2 KiB   4 KiB   8 KiB  12 KiB  16 KiB
// SET over existing keys           -34%    -36%     -9%     -1%     +9%
// insert-heavy SET/DEL 1:3           -5%     -4%     +4%              +9%
// Use a strict 8 KiB boundary. The server must re-measure this on its hardware.
// The maintainer's table below, which chose 512 B, predates in-place overwrite
// of external values; it does not determine today's prebuild boundary.
// Maintainer's 8-instance pinned box results, PRE -> POST rate change (floor +/-1.6-2%):
// boundary    SET 1s 1024    SET 1s 256    SET 2s 1024    MSET 1s 1024    MSET 1s 256
//   192 B     +3.6..+5.1%    -9.0..-9.5%  -0.5..+0.9%   +3.0..+3.5%    -13.6..-17.7%
//   512 B       +5.9%          +0.6%         -0.6%          +2.7%           -1.9%
//   768 B       +4.4%          -0.9%         +0.2%          +5.3%           -0.9%
// 192 B used v5/v6 references; 512/768 B used v6 (d90843b96). Pick 512 B: retain
// owner-born placement at 256 B and the hot-copy gain at 1 KiB, including 513-768 B
// in the policy. No middle-size gain is claimed. MSETNX always stays owner-side;
// its 512 B arm's -3.0% control read is pending pooling (768 B: +0.8%). Mainline's
// 16:03 ruling: keep 512 unless pooled MSETNX stays <= -3%, then switch to 768.
// Keep the comparison out of caller TUs; bisect by rebuilding this constant only.
#ifndef TOMO_L4_PREBUILD_THRESHOLD
/* TOMO_TOOL_ANCHOR l4-prebuild-threshold */
#define /* TOMO_TOOL_BIND TOMO_L4_PREBUILD_THRESHOLD */ TOMO_L4_PREBUILD_THRESHOLD 8192
#endif
static_assert(TOMO_L4_PREBUILD_THRESHOLD >= kEmbedCap);

#ifndef TOMO_EMBEDFIT_POLICY_ONLY
namespace {
// Reuse the existing sidecar lane; never a borrowed reply. The handler detaches before any
// notification can claim that lane. IO cleans refused posts; the owner cleans admission/prepare
// errors before publishing Done, so every completed ordinary Op retains the original WB shape.
constexpr int32_t kPrebuiltSetMarker = -6;

struct PrebuiltSetValue {
    KvObj* object;
    explicit PrebuiltSetValue(Op& op)
        : object(reinterpret_cast<KvObj*>(const_cast<char*>(op.zc_ptr))) {
        if (!object || op.zc_shard != kPrebuiltSetMarker) std::abort();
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
        if (expire >= 0 && expire < sh.now_ms()) notify_elapsed_set(sh, op, op.key());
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
// The kind-A control patches only this predicate to false in a COPY of POST. noipa prevents
// cloning/constant propagation, so both arms have identical text sizes and symbol addresses.
__attribute__((noipa)) bool l4prebuild_policy(uint32_t bytes) {
    return bytes > TOMO_L4_PREBUILD_THRESHOLD;
}

#ifndef TOMO_EMBEDFIT_POLICY_ONLY
void l4prebuild_prepare_set(Op& op) {
    if (!l4prebuild_policy(op.arg(2).n)) return;
    // Best effort: an allocation failure leaves the exact original handler and OOM/option
    // precedence on the owner, including SET NX/XX that need not write at all.
    KvObj* value = kvobj_new_string(op.key(), op.arg(2));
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
    op.zc_ptr = reinterpret_cast<const char*>(value);
    op.zc_len = 0;
    op.zc_shard = kPrebuiltSetMarker;
}

void l4prebuild_discard_set(Op& op) {
    if (op.zc_shard != kPrebuiltSetMarker) return;
    PrebuiltSetValue unused(op);
}

#endif  // TOMO_EMBEDFIT_POLICY_ONLY
}  // namespace tomo
