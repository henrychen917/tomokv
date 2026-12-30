// Strict-only mechanisms live in this translation unit so their bodies do not
// consume existing parser, owner or command translation units' inline budgets.
#include "io_loop.h"
#include "reorder.h"
#include "../cmd/notify_batch.h"

namespace tomo {
#if TOMO_STRICT_BUILD || defined(TOMO_MDBQSBR_TEST)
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

#endif

namespace {
constexpr const char* names[] = {"waits_unfinished", "waits_watermark", "waits_publish",
                                 "local_inline_hits", "local_inline_fallbacks", "waits_ack_watermark"
#if TOMO_STRICT_BUILD
                                 , "mkread_attempts", "mkread_retries", "mkread_fallbacks"
                                 , "mkread_lean_single", "mkread_lean_remote", "mkread_lean_owner"
                                 , "mkread_lean_vremote"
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
        // Keep the event indices used by DEBUG and the parser fixtures.
        const auto event = static_cast<StrictOrderEvent>(i);
        if (event == StrictOrderEvent::Unfinished || event == StrictOrderEvent::Watermark ||
            event == StrictOrderEvent::InlineHit || event == StrictOrderEvent::InlineFallback)
            continue;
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

#if !TOMO_STRICT_BUILD && defined(TOMO_MDBQSBR_TEST)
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

// Must this finished reply wait here for the log? A write and an EXEC were held by the thread that
// completed them, with everything they show. Of the rest, reads show data, and FUNCTION posts its
// record from this thread. Nothing else may wait: a receipt can stay open for as long as a script
// runs, and what clients get meanwhile (BUSY, the commands that stop it, INFO) shows no write.
static bool reply_needs_cover(const Op& op, bool script_busy) {
    if (op.has_multi_state() || !op.spec) return false;
    const uint32_t flags = op.spec->flags;
    if (flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) return false;
    const auto says = [&](std::string_view text) {
        return op.reply.size() >= text.size() &&
               !std::memcmp(op.reply.data(), text.data(), text.size());
    };
    // The command has not run: it is queued for an EXEC, a busy script was in its way, or its
    // block timed out and retirement will write that.
    if (says("+QUEUED") || (script_busy && says("-")) ||
        (op.has_blocking_state() && !op.replied())) return false;
    const auto is = [&](const char* name) { return Slice(op.spec->name) == Slice(name); };
    if ((flags & CmdFlags::Readonly) || ((flags & CmdFlags::ConfigRoute) && is("DBSIZE")))
        return true;
    return (flags & CmdFlags::OrderedLocal) && is("FUNCTION") && !script_busy && !says("-");
}

// Whose data it shows. False: no owner stands for it. A FUNCTION record is posted already, by the
// thread that ran the command, and it waits for the log alone.
static bool add_shown_owners(Server& server, const Op& op, AofManager::Owners& owners) {
    const uint32_t flags = op.spec->flags;
    if (flags & CmdFlags::OrderedLocal) return false;
    if (op.has_blocking_state()) {
        blocking_participants(server, op, owners.words);
        return true;
    }
    if (op.has_scatter_state()) {
        if (xshard_participants(*op.scatter_state(), owners.words)) return true;
    } else if ((flags & CmdFlags::MultiShard) && (flags & CmdFlags::ReadLocalEligible)) {
        // MGET that no owner served in fragments. Its keys stay valid until it retires.
        for (uint32_t i = 1; i < op.argc(); ++i)
            owners.add(server.worker_of_shard(
                server.router().shard_of(FlatStore::hash_key(op.arg(i)))));
        return true;
    } else if (op.shard >= 0 && !(flags & (CmdFlags::MultiShard | CmdFlags::AllShards |
                                           CmdFlags::Blocking | CmdFlags::ConfigRoute))) {
        owners.add(server.worker_of_shard(op.shard));
        return true;
    }
    owners = AofManager::Owners::all();
    return true;
}

bool IoLoop::aof_shows_uncovered(Client& client) const {
    if (!srv_->aof().holds_replies(self_->id())) return false;
    AofManager::Owners owners;
    const auto& rob = client.rob();
    for (uint64_t id = rob.flush_id(); id != rob.dispatch_id(); ++id)
        if (reply_needs_cover(rob.at(id), true)) add_shown_owners(*srv_, rob.at(id), owners);
    return !srv_->aof().covers(owners);
}

uint32_t IoLoop::aof_gate_replies() {
    AofManager& aof = srv_->aof();
    const uint32_t io = self_->id();
    auto& limits = aof.reply_limits(io);
    limits.replies.clear();
    limits.next = 0;
    const bool gated = aof.gates_replies();
    const bool script_busy = script_busy_global_->load(std::memory_order_relaxed) != 0;
    AofManager::Waiters held;
    const auto release = [&](Client* client, uint64_t end) {
        limits.replies.emplace_back(client, end);
        pending_serve_.push_back(client);
    };
    // Acquire every finished prefix first. The look at the owners then covers what they can show.
    for (size_t left = pending_serve_.size(); left; --left) {
        Client* c = pending_serve_.front();
        pending_serve_.pop_front();
        const auto& rob = c->rob();
        uint64_t end = rob.flush_id();
        AofManager::Owners owners;
        // Staged output (pushes, the rest of a long reply) waits for what is posted by now: nobody
        // knows any more whose data it shows.
        bool needs_cover = !c->dead() && !c->nothing_to_write();
        uint64_t sequence = needs_cover && gated ? aof.posted_sequence() : 0;
        [[maybe_unused]] const bool idle =
            !c->dead() && !needs_cover && !c->is_tls() && !rob.quiesced();
        for (; !c->dead() && end != rob.dispatch_id(); ++end) {
            const Op& op = rob.at(end);
            if (op.state.load(std::memory_order_acquire) != OpState::Done) break;
            if (!gated || !reply_needs_cover(op, script_busy)) continue;
            needs_cover = true;
            if (!add_shown_owners(*srv_, op, owners)) sequence = aof.posted_sequence();
        }
        if (gated && needs_cover) {
            // out of the ready list, with its pin
            held.push_back({c, nullptr, end, owners, false, sequence});
            continue;
        }
#if !TOMO_STRICT_BUILD
        // The limited serve queues a client with unfinished operations again. Their completion
        // notice brings it back, no pass has to look for it.
        if (idle && end == rob.flush_id()) {
            c->set_serve_pending(false);
            continue;
        }
#endif
        release(c, end);
    }
    aof.hold_replies(io, held);
    for (const auto& reply : held) release(reply.client, reply.end);  // the log closed instead
    while (aof.take_covered_replies(io, held))
        for (const auto& reply : held) release(reply.client, reply.end);
    limits.apply = aof.holds_replies(io);
    return aof.replies_unposted(io);  // look again soon, no wake follows a publication
}

uint64_t IoLoop::aof_reply_limit(const Client& client) const {
    auto& limits = srv_->aof().reply_limits(self_->id());
    if (!limits.apply) return UINT64_MAX;
    // The serve visits the ready list in order, so the next entry is this client's, unless a dead
    // one was skipped. A client that joined since the gate has no entry: nothing leaves.
    for (size_t at = limits.next; at < limits.replies.size(); ++at)
        if (limits.replies[at].first == &client) {
            limits.next = at + 1;
            return limits.replies[at].second;
        }
    return client.rob().flush_id();
}

void IoLoop::aof_reopen_replies() {
    AofManager::Waiters replies;
    while (srv_->aof().take_covered_replies(self_->id(), replies, true))
        for (const auto& reply : replies) pending_serve_.push_back(reply.client);
    // Finish local WAITAOF while this log is closed. Before the next ordinary
    // timer pass another enable can have taken its place. Replica waits keep
    // their own deadline. Take a copy because completion removes the timer.
    for (size_t i = 0; i < deferred_timers_.size();) {
        const auto timer = deferred_timers_[i];
        if (timer.kind == DeferredTimerKind::WaitZero &&
            server_tail_wait_ready(timer.client->rob().at(timer.op_id), timer.client))
            finish_client_timer(i, timer);
        else
            ++i;
    }
}

// Done can precede global visibility while another commit bracket is open.
// Acquire each completed slot before drawing an upper bound on its ticket.
// A fixed prefix also prevents WB from draining a newer Done after this check.
uint64_t IoLoop::strict_retire_limit(Client& client) {
#if TOMO_STRICT_BUILD
    auto& rob = client.rob();
    uint64_t end = rob.dispatch_id();
    if (__builtin_expect(srv_->aof().configured(), false))
        end = std::min(end, aof_reply_limit(client));
    uint64_t ready = rob.flush_id();
    for (; ready < end; ++ready) {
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
    uint64_t end = rob.dispatch_id();
    if (__builtin_expect(srv_->aof().configured(), false))
        end = std::min(end, aof_reply_limit(client));
    uint64_t ready = rob.flush_id(), first_write = end;
    for (; ready < end; ++ready) {
        const Op& op = rob.at(ready);
        if (op.state.load(std::memory_order_acquire) != OpState::Done) break;
        if (first_write == end && (op.has_multi_state() ||
            (op.spec && (op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)))))
            first_write = ready;
    }
    if (!strict_order_) return ready;  // appendfsync always: only the log's cut applies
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

template <bool HasTls, bool kEp, bool Fused>
uint32_t IoLoop::strict_serve() {
    return wb_rule::Phase2::serve<HasTls, kEp, IoLoop, Fused, true>(*this);
}
template <bool HasTls, bool kEp, bool Fused>
uint32_t IoLoop::aof_serve() {
    uint32_t work = aof_gate_replies();
    if (!pending_serve_.empty()) work += strict_serve<HasTls, kEp, Fused>();
    srv_->aof().reply_limits(self_->id()).apply = false;  // they belong to this pass
    return work;
}
#define STRICT_SERVE(H, E, F) \
    template uint32_t IoLoop::strict_serve<H, E, F>(); \
    template uint32_t IoLoop::aof_serve<H, E, F>();
STRICT_SERVE(false, false, false)
STRICT_SERVE(false, false, true)
STRICT_SERVE(false, true, false)
STRICT_SERVE(false, true, true)
STRICT_SERVE(true, false, false)
STRICT_SERVE(true, false, true)
STRICT_SERVE(true, true, false)
STRICT_SERVE(true, true, true)
#undef STRICT_SERVE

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
    notify_behind_connection(*client, *chain);
    pubsub_notification_enqueue(std::move(chain));
    return PubSubStartResult::Async;
}

// Strict tracking stages use the notification FIFO just like keyspace messages.
// The outstanding count includes forwards created before their parent releases.
void IoLoop::strict_tracking_send(const std::shared_ptr<PubSubNotificationChain>& chain) {
    // One share for this stage itself: it holds the chain until every recipient is posted.
    chain->tracking_pending.store(1, std::memory_order_relaxed);
    if (chain->tracking_flush)
        strict_tracking_flush(srv_->climon_tracking_io_mask(), chain);
    else
        tracking_post_keys(chain->tracking_keys, chain->tracking_writer, chain);
    strict_tracking_done(chain);
}

// A pass-boundary flush flag carries no acknowledgement. A strict fallback
// instead sends the same keyless control as FLUSH with a share of the
// current stage. No key payload enters a full inbox. Only the front stage
// of each issuer can have controls in flight.
void IoLoop::strict_tracking_flush(ClimonIoMask targets,
                                   const std::shared_ptr<PubSubNotificationChain>& chain, bool forwarded) {
    if (!targets) return;
    srv_->tracking_flush_requested();
    for (uint32_t io : srv_->placement().ifid_threads()) {
        if (!targets.contains(io)) continue;
        ClimonEvent event(*this, PubSubEventKind::TrackingFlush);
        event->origin_io = self_->id();
        event->target_io = io;
        event->route_mask = targets;
        event->rebind = forwarded;
        event->notification = chain;
        chain->tracking_pending.fetch_add(1, std::memory_order_relaxed);
        event.post(io);
    }
}

void IoLoop::strict_tracking_done(const std::shared_ptr<PubSubNotificationChain>& chain) {
    if (chain->tracking_pending.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
    ClimonEvent done(*this, PubSubEventKind::NotificationContinue);
    done->notification = chain;
    done.post(chain->coordinator_io);
}

std::shared_ptr<PubSubNotificationChain> notify_tracking_multi_chain(
    NotifyBatch* batch, uint64_t writer, uint64_t unit) {
    if (!batch || !batch->tracking_stamp || batch->tracking_lost) return {};
    auto records = batch->child(unit);
    std::shared_ptr<PubSubNotificationChain> chain;
    const auto selected = [](const auto* record) {
        return (record->routes & NOTIFY_TRACKING) && !(record->routes & NOTIFY_TRACKING_SENT) &&
               record->event != NotifyEventId::Keymiss;
    };
    try {
        for (const auto* record : records) {
            if (!selected(record)) continue;
            if (!chain) chain = std::make_shared<PubSubNotificationChain>();
            chain->tracking_keys.push_back({0, false, batch->tracking_stamp,
                                            std::string(record->key.p, record->key.n)});
        }
    } catch (const std::bad_alloc&) {
        batch->tracking_lost = true;  // the stage must cover the entire cache
        return {};
    }
    if (!chain) return {};
    chain->tracking_writer = writer;
    for (auto* record : records)
        if (selected(record)) record->routes |= NOTIFY_TRACKING_SENT;
    return chain;
}

// All owners have joined. Transfer lost tracking to exactly one ordered
// stage before exposing any subsequent child. Preserve the batch's other
// events, and never mutate the shared allocation-failure sentinel.
std::shared_ptr<PubSubNotificationChain> notify_tracking_multi_stage(
    std::atomic<NotifyBatch*>& slot, uint64_t writer, uint64_t unit) {
    auto* batch = slot.load(std::memory_order_acquire);
    if (!batch) return {};
    if (batch != notify_lost_batch()) {
        auto chain = notify_tracking_multi_chain(batch, writer, unit);
        if (!batch->tracking_lost) return chain;
    }
    auto flush = std::make_shared<PubSubNotificationChain>();
    flush->tracking_flush = true;
    if (batch == notify_lost_batch()) {
        slot.store(nullptr, std::memory_order_release);
    } else {
        // Also cover a partially copied child. Later children and retirement
        // must not send a second invalidation for this same committed unit.
        for (auto* record : batch->range(0, batch->total))
            if (record->routes & NOTIFY_TRACKING) record->routes |= NOTIFY_TRACKING_SENT;
        batch->tracking_lost = false;
    }
    return flush;
}
}  // namespace tomo
