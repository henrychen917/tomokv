#pragma once
#include "notify.h"
#include "../core/shard.h"

namespace tomo {
// Keep the inactive path inside scatter execution even when the translation unit
// exceeds the compiler's inlining budget. Both constructors need the guarantee.
class NotifyExecutionScope {
public:
    // Pointer form: an internal fragment with no client carries no Op at all (the connection-close
    // watch release posts exactly that). Such a fragment is always disarmed, and a disarmed scope
    // never reads its Op, so it must not be forced to invent a reference.
    // `own`: a command of its own inside another one, not a part of it.
    [[gnu::always_inline]] NotifyExecutionScope(Shard& shard, Op* op, bool active,
                                                uint32_t order_base = 0, bool own = false) {
        if (!active || !op) return;
        tracking_observe_read(shard, *op);
        shard_ = &shard;
        carrier_ = shard.notify_carrier();
        source_ = shard.notify_source();
        order_base_ = shard.notify_order_base();
        if (carrier_ && !own)
            notify_execute_source(shard, *op, order_base);
        else
            notify_execute_enter(shard, *op, *op, order_base);
    }
    [[gnu::always_inline]] NotifyExecutionScope(Shard& shard, Op& op, bool active,
                                                uint32_t order_base = 0)
        : NotifyExecutionScope(shard, &op, active, order_base) {}
    ~NotifyExecutionScope();
    NotifyExecutionScope(const NotifyExecutionScope&) = delete;
    NotifyExecutionScope& operator=(const NotifyExecutionScope&) = delete;

private:
    Shard* shard_ = nullptr;
    Op* carrier_ = nullptr;
    Op* source_ = nullptr;
    uint32_t order_base_ = 0;
};

}
