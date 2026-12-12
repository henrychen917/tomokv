// Strict-only mechanisms live in this translation unit so their bodies do not
// consume existing parser, owner or command translation units' inline budgets.
#include "io_loop.h"
#include "reorder.h"
#include "../cmd/notify_batch.h"

namespace tomo {
#include "strict_order_r7.inc"
template <bool NoBorrow, uint32_t BatchOps>
IoLoop::DispatchResult IoLoop::strict_dispatch(Client* c) {
    return parse_and_dispatch<NoBorrow, BatchOps, true>(c);
}
template <bool NoBorrow, uint32_t BatchOps>
IoLoop::DispatchResult IoLoop::r7_strict_dispatch(Client* c) {
    return r7_parse_and_dispatch<NoBorrow, BatchOps, true>(c);
}
template IoLoop::DispatchResult IoLoop::strict_dispatch<false, 0>(Client*);
template IoLoop::DispatchResult IoLoop::strict_dispatch<true, 0>(Client*);
template IoLoop::DispatchResult IoLoop::strict_dispatch<false, 32>(Client*);
template IoLoop::DispatchResult IoLoop::strict_dispatch<true, 32>(Client*);
template IoLoop::DispatchResult IoLoop::r7_strict_dispatch<false, 32>(Client*);
template IoLoop::DispatchResult IoLoop::r7_strict_dispatch<true, 32>(Client*);


template IoLoop::DispatchResult IoLoop::parse_and_dispatch<false, 0, true>(Client*);
template IoLoop::DispatchResult IoLoop::parse_and_dispatch<true, 0, true>(Client*);
template IoLoop::DispatchResult IoLoop::parse_and_dispatch<false, 32, true>(Client*);
template IoLoop::DispatchResult IoLoop::parse_and_dispatch<true, 32, true>(Client*);
template IoLoop::DispatchResult IoLoop::r7_parse_and_dispatch<false, 32, true>(Client*);
template IoLoop::DispatchResult IoLoop::r7_parse_and_dispatch<true, 32, true>(Client*);

namespace {
constexpr const char* names[] = {"waits_unfinished", "waits_watermark", "waits_publish",
                                 "local_inline_hits", "local_inline_fallbacks", "waits_ack_watermark"
#if TOMO_STRICT_BUILD
                                 , "mkread_attempts", "mkread_retries", "mkread_fallbacks"
                                 , "mkread_lean_single", "mkread_lean_remote", "mkread_lean_owner"
                                 , "mkread_lean_vremote", "lean_window_over"
#endif
};
static_assert(sizeof(names) / sizeof(names[0]) == static_cast<unsigned>(StrictOrderEvent::Count));
}

void strict_order_note(Server& server, uint32_t tid, StrictOrderEvent event) {
    auto* row = server.strict_order_counters(tid);
    if (!row) return;  // state-only fixtures may select a parser without a strict boot
    auto& counter = row->values[static_cast<unsigned>(event)];
    counter.store(counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

void append_strict_order_info(std::string& out, const Server& server) {
    out += "strict_order:1\r\n";
    for (unsigned i = 0; i < static_cast<unsigned>(StrictOrderEvent::Count); ++i) {
        uint64_t sum = 0;
        for (uint32_t tid = 0; tid < server.nthreads(); ++tid)
            if (const auto* row = server.strict_order_counters(tid))
                sum += row->values[i].load(std::memory_order_relaxed);
#if TOMO_STRICT_BUILD
        if (i >= static_cast<unsigned>(StrictOrderEvent::MkreadAttempts)) {
            out += "strict_" + std::string(names[i]) + ":" + std::to_string(sum) + "\r\n";
            continue;
        }
#endif
        out += "strict_order_" + std::string(names[i]) + ":" + std::to_string(sum) + "\r\n";
    }
}

std::string strict_order_debug(const Server& server) {
    std::string out;
    if (!server.cfg().strict_order) return out;
    for (uint32_t tid = 0; tid < server.nthreads(); ++tid) {
        out += std::to_string(tid);
        const auto* row = server.strict_order_counters(tid);
        for (unsigned i = 0; i < static_cast<unsigned>(StrictOrderEvent::Count); ++i)
            out += " " + std::string(names[i]) + " " +
                std::to_string(row ? row->values[i].load(std::memory_order_relaxed) : 0);
        out += "\n";
    }
    return out;
}

void IoLoop::note_strict_wait(StrictOrderEvent event) {
    strict_order_note(*srv_, self_->id(), event);
}

#if !TOMO_STRICT_BUILD
bool IoLoop::strict_commits_visible() const {
#ifdef TOMO_STRICT_NC_WATERMARK
    return true;
#else
    // Order matters: S acquired Done before we sample this upper bound.
    const uint64_t drawn = srv_->atomic_commit_drawn();
    return srv_->atomic_snapshot() >= drawn;
#endif
}

#endif

#if TOMO_STRICT_BUILD
bool IoLoop::strict_older_writes_performed(Client& client) {
#ifdef TOMO_STRICT3_EXEC_NO_WAIT
    return true; // negative-control: bypass admission's shared performed predicate
#else
    auto& rob = client.rob();
    uint64_t target = 0;
    for (uint64_t id = rob.flush_id(); id != rob.dispatch_id(); ++id) {
        const Op& op = rob.at(id);
        // IO wrote the classification before publication. EXEC's barrier is
        // also a writer; conservatively waiting for other barriers is harmless.
        if (!(op.ord_flags & (order::NB | order::Barrier))) continue;
        const auto state = op.state.load(order::sc);
        if (state != OpState::Done && state != OpState::AofWait) return false;
        target = std::max(target, op.ord_x.load(order::acquire));
    }
    return !srv_->strict_m_wait(self_->id(), target);
#endif
}
#endif

// Done can precede global visibility while another commit bracket is open.
// Acquire each completed slot before drawing an upper bound on its ticket.
// A fixed prefix also prevents WB from draining a newer Done after this check.
uint64_t IoLoop::strict_retire_limit(Client& client) {
#if TOMO_STRICT_BUILD
    auto& rob = client.rob();
    const uint64_t end = rob.dispatch_id();
    uint64_t ready = rob.flush_id();
    for (; ready != end; ++ready) {
        const Op& op = rob.at(ready);
        if (op.state.load(order::acquire) != OpState::Done) break;
#ifndef TOMO_STRICT3_NO_ACK_M
        const uint64_t x = op.ord_x.load(order::acquire);
        if (x && srv_->strict_m_wait(self_->id(), x)) {
            note_strict_wait(StrictOrderEvent::AckWatermark);
            break;
        }
#endif
    }
    // M is monotone: one sample after the walk bounds every admitted X. Rob::drain
    // checks each reply against it as the reply actually retires.
    order::retire_cut = {&rob, ready, srv_->atomic_snapshot()};
    return ready;
#else
    auto& rob = client.rob();
    const uint64_t end = rob.dispatch_id();
    uint64_t ready = rob.flush_id(), first_write = end;
    for (; ready != end; ++ready) {
        const Op& op = rob.at(ready);
        if (op.state.load(std::memory_order_acquire) != OpState::Done) break;
        if (first_write == end && (op.has_multi_state() ||
            (op.spec && (op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)))))
            first_write = ready;
    }
#ifndef TOMO_STRICT_NC_ACK
    if (first_write != end) {
        const uint64_t drawn = srv_->atomic_commit_drawn();
        if (srv_->atomic_snapshot() < drawn) {
            note_strict_wait(StrictOrderEvent::AckWatermark);
            return first_write;
        }
    }
#endif
    return ready;
#endif
}

template <bool HasTls, bool kEp, bool Fused, bool Reordered>
uint32_t IoLoop::strict_serve() {
    if constexpr (Reordered)
        return wb_rule::HeldPhase2::serve<HasTls, kEp, IoLoop, Fused, true>(*this);
    else
        return wb_rule::Phase2::serve<HasTls, kEp, IoLoop, Fused, true>(*this);
}
#define STRICT_SERVE(H, E, F) \
    template uint32_t IoLoop::strict_serve<H, E, F, false>(); \
    template uint32_t IoLoop::strict_serve<H, E, F, true>();
STRICT_SERVE(false, false, false)
STRICT_SERVE(false, false, true)
STRICT_SERVE(false, true, false)
STRICT_SERVE(false, true, true)
STRICT_SERVE(true, false, false)
STRICT_SERVE(true, false, true)
STRICT_SERVE(true, true, false)
STRICT_SERVE(true, true, true)
#undef STRICT_SERVE

#if !TOMO_STRICT_BUILD
template <bool Fused>
void ExLoopT<Fused>::strict_local_read_begin() {
    flush_xshard_commits();  // once per parse pass, before any inline capture
    // An idle IO can parse immediately after waking, before its next owner
    // turn refreshes this clock. Inline reads must not accept an expired value
    // using the timestamp from before that sleep.
    cached_now_ms_ = realtime_ms();
}

template <bool Fused>
ReadLocalFallbackReason ExLoopT<Fused>::strict_local_read(Op& op) {
    if (__builtin_expect(srv_->climon_armed() & Server::kClimonTracking, false))
        tracking_observe_local(*srv_, op);
    const bool special = command_is_read_local_special(*op.spec);
    const auto prepared = prepare_local_read(op, special ? nullptr : &srv_->shard(op.shard).store(),
                                              special);
    if (prepared.fallback != ReadLocalFallbackReason::None) {
        strict_order_note(*srv_, self_->id(), StrictOrderEvent::InlineFallback);
        return prepared.fallback;
    }
    auto& stats = self_->read_local_stats();
    ++stats.hits;
    stats.keyspace_hits += prepared.keyspace_hits;
    stats.keyspace_misses += prepared.keyspace_misses;
    if (special) {
        if (read_local_mget(op)) ++stats.mget_local_hits;
        else {
            auto& hits = self_->read_local_hash_stats().hits;
            hits.store(hits.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        }
    }
    self_->note_command(op.spec->id);
    strict_order_note(*srv_, self_->id(), StrictOrderEvent::InlineHit);
    return ReadLocalFallbackReason::None;
}
template void ExLoopT<true>::strict_local_read_begin();
template ReadLocalFallbackReason ExLoopT<true>::strict_local_read(Op&);

#endif

IoLoop::PubSubStartResult IoLoop::pubsub_start_publish_chained(Client* client, Op& op) {
    LatencyTrackingScope latency(self_->id(), op);
    const bool shard = op.cmd_name().eq_icase("spublish");
    if (!(shard ? srv_->pubsub_any_shard_subscribers() : srv_->pubsub_any_subscribers())) {
        reply_int(op.sink(), 0);
        return PubSubStartResult::Sync;
    }
    // As for ordinary PUBLISH, local.pending keeps the tracked client alive
    // through disconnect cleanup. ROB publication precedes any home request.
    struct Completion {
        IoLoop* loop;
        uint64_t conn_id;
        uint64_t op_id;
    };
    auto completion = std::make_shared<Completion>(Completion{this, client->id(), client->rob().dispatch_id()});
    auto chain = std::make_shared<PubSubNotificationChain>();
    chain->items.push_back({pubsub_string(op.arg(1)), pubsub_string(op.arg(2)), &op, shard});
    chain->completed = [](void* opaque) {
        const auto* done = static_cast<Completion*>(opaque);
        IoLoop& loop = *done->loop;
        // Resolve identity before touching the client or its ROB. Disconnect
        // cleanup cannot release this record while its publisher is pending.
        auto it = loop.pubsub_local_.find(done->conn_id);
        if (it == loop.pubsub_local_.end() || !it->second.pending || !it->second.client) return;
        auto& local = it->second;
        Client* client = local.client;
        client->rob().at(done->op_id).state.store(OpState::Done, std::memory_order_release);
        loop.enqueue_serve(client);
        loop.mark_active(client);
        --local.pending;
#if TOMO_STRICT_BUILD
        if (!local.pending) client->barrier_release(BarrierOwner::Publish);
#endif
        loop.srv_->pubsub_pending_finished();
        if (!client->closing() && !local.pending && local.channels.empty() &&
            local.patterns.empty() && local.shard_channels.empty() && !local.cleanup_started)
            loop.pubsub_local_.erase(it);
    };
    chain->completion = completion.get();
    chain->completion_owner = std::move(completion);
    ++pubsub_track(client).pending;
    srv_->pubsub_pending_started();
#if TOMO_STRICT_BUILD
    if (!client->barrier_held_by(BarrierOwner::Publish)) barrier_arm(client, BarrierOwner::Publish);
#endif
    client->rob().publish();
    pubsub_notification_enqueue(std::move(chain));
    return PubSubStartResult::Async;
}

// Strict tracking stages use the notification FIFO just like keyspace messages.
// The outstanding count includes forwards created before their parent releases.
void IoLoop::strict_tracking_send(const std::shared_ptr<PubSubNotificationChain>& chain) {
    const ClimonIoMask mask = srv_->climon_tracking_io_mask();
    uint32_t count = 0;
    for (uint32_t io : srv_->placement().ifid_threads()) if (mask.contains(io)) ++count;
    chain->tracking_pending.store(count, std::memory_order_relaxed);
    if (!count) {
        auto* done = pubsub_new_event(PubSubEventKind::NotificationContinue);
        done->notification = chain;
        pubsub_post(self_->id(), done);
        return;
    }
    for (uint32_t io : srv_->placement().ifid_threads()) {
        if (!mask.contains(io)) continue;
        auto* event = pubsub_new_event(PubSubEventKind::TrackingInvalidate);
        event->origin_io = self_->id();
        event->target_io = io;
        event->caller_id = chain->tracking_writer;
        event->route_mask = mask;
        event->items = chain->tracking_keys;
        event->notification = chain;
        pubsub_post(io, event);
    }
}

void IoLoop::strict_tracking_done(PubSubEvent& event) {
    const auto& chain = event.notification;
    if (chain->tracking_pending.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
    auto* done = pubsub_new_event(PubSubEventKind::NotificationContinue);
    done->notification = chain;
    pubsub_post(chain->coordinator_io, done);
}

std::shared_ptr<PubSubNotificationChain> notify_tracking_multi_chain(
    NotifyBatch* batch, uint64_t writer, uint32_t order) {
    if (!batch || !batch->tracking_stamp) return {};
    std::shared_ptr<PubSubNotificationChain> chain;
    const auto selected = [order](const NotifyRecordImpl& record) {
        return record.order >= order && record.order - order < 0x10000u &&
               (record.routes & NOTIFY_TRACKING) && !(record.routes & NOTIFY_TRACKING_SENT) &&
               record.event != NotifyEventId::Keymiss;
    };
    const auto append = [&](const NotifyRecordImpl& record) {
        if (!selected(record)) return;
        if (!chain) chain = std::make_shared<PubSubNotificationChain>();
        chain->tracking_keys.push_back({0, false, batch->tracking_stamp,
                                        std::string(record.key.p, record.key.n)});
    };
    for (uint32_t i = 0; i < batch->inline_size; ++i) append(batch->inline_records[i]);
    for (const auto& record : batch->spill) append(record);
    if (!chain) return {};
    chain->tracking_writer = writer;
    // Leave the original tracking route for local read-enrollment replay.
    const auto mark = [&](NotifyRecordImpl& record) {
        if (selected(record)) record.routes |= NOTIFY_TRACKING_SENT;
    };
    for (uint32_t i = 0; i < batch->inline_size; ++i) mark(batch->inline_records[i]);
    for (auto& record : batch->spill) mark(record);
    return chain;
}
}  // namespace tomo
