// CLIENT tracking integration with transaction execution and notification retirement.
// The connection IO owns receipt maps and the stack visitor contexts below; executor
// handlers borrow the selected receipt until completion. Keep receipt-table instantiations out
// of xshard.cc so transaction changes cannot replace ordinary-path COMDATs.
#include "../core/io_loop.h"
#include "acl.h"
#include "blocking.h"
#include "multi.h"
#include "notify_batch.h"

namespace tomo {

void tracking_execute_read(Shard& shard, Op& op) {
    // WATCH selects handler_notify even for a read. The tracking receipt uses
    // that slot as its tag, so forward to the original observed handler.
    const auto& read = *static_cast<const IoLoop::TrackingRead*>(op.spec);
    read.original->handler_notify(shard, op);
}

IoLoop::ClimonStartResult IoLoop::tracking_ack_enable(Client* client, Op& op) {
    // Owners may still be draining a pass whose notification mask predates ON.
    // For the current dispatch slot, defer acknowledgement until the owners'
    // config refresh applies this publication. The TrackingOn timer uses the
    // conditional deferred-timer service shared with WAIT; handlers and owner
    // passes with an unchanged config version do not poll tracking readiness.
    const uint64_t version = srv_->live_config_snapshot(self_->id()).version;
    if (clientcompat_post() && !tracking_ready(version) &&
        &op == &client->rob().at(client->rob().dispatch_id())) {
        try {
            append_client_timer(DeferredTimer{client,
                                              client->rob().dispatch_id(),
                                              version,
                                              0,
                                              {},
                                              DeferredTimerKind::TrackingOn});
        } catch (const std::bad_alloc&) {
            reply_err(op.sink(), "ERR out of memory");
            return ClimonStartResult::Sync;
        }
        client->rob().publish();
        barrier_arm(client, BarrierOwner::PubSub);
        mark_active(client);
        tracking_wake_workers();
        return ClimonStartResult::Async;
    }
    reply_ok(op.sink());
    return ClimonStartResult::Sync;
}

// A sleeping worker applies the publication, and says whether an older write is left, when it is told.
void IoLoop::tracking_wake_workers() {
    for (const uint32_t io : srv_->placement().ifid_threads())
        if (io != self_->id()) srv_->thread(io).knock(*self_, ring_);
}

namespace {
// Can this command still change something that others read? A command that only waits for others asks the
// mask when it goes on.
bool write_under_way(const Op& op) {
    if (op.state.load(std::memory_order_acquire) == OpState::Done) return false;
    if (op.has_blocking_state()) return !blocking_namespace_quiesced(op);
    return op.has_multi_state() ||
           (op.spec &&
            (op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite | CmdFlags::ScriptRoute)));
}

// Only what is posted counts: it ends without any further command being taken, so whoever stops the dispatch
// and waits for all connections cannot wait in a circle with this. What is not posted yet gets its row then.
bool write_left(const Client& client, uint64_t end) {
    const auto& rob = client.rob();
    for (uint64_t id = rob.flush_id(); id < end; ++id)
        if (write_under_way(rob.at(id))) return true;
    return false;
}
}  // namespace

bool IoLoop::tracking_none_left() {
    const uint64_t since = srv_->tracking_since();
    if (tracking_none_left_since_ >= since) return true;
    if (srv_->tracking_fence() < since) return false;
    if (tracking_older_since_ != since) {
        tracking_older_.clear();
        tracking_older_ticket_ = 0;
        const auto note = [&](Client* client) {
            if (!client) return;
            const uint64_t end = client->rob().dispatch_id();
            if (write_left(*client, end)) tracking_older_.emplace_back(client, end);
        };
        try {
            for (Client* client : self_->clients()) note(client);
            for (Client* client : active_.v)  // one that is closing has left the list of clients
                if (client && client->closing()) note(client);
        } catch (const std::bad_alloc&) {
            return false;  // the next pass begins again
        }
        tracking_older_since_ = since;
    }
    std::erase_if(tracking_older_, [](const auto& older) { return !write_left(*older.first, older.second); });
    if (!tracking_older_.empty()) return false;
    // What is over is not yet shown: the next read finds it when the watermark has passed its ticket.
    if (!tracking_older_ticket_) tracking_older_ticket_ = srv_->atomic_commit_drawn();
    if (srv_->atomic_snapshot() < tracking_older_ticket_) return false;
    tracking_none_left_since_ = since;
    srv_->tracking_none_left(self_->id(), since);
    return true;
}

bool IoLoop::tracking_none_left_soon() const {
    const uint64_t since = srv_->tracking_since();
    if (!(climon_armed_cached_ & Server::kClimonTracking) || tracking_none_left_since_ >= since)
        return false;
    if (tracking_older_since_ != since) return srv_->tracking_fence() >= since;
    return std::ranges::none_of(
        tracking_older_, [](const auto& older) { return write_left(*older.first, older.second); });
}

bool IoLoop::tracking_ready(uint64_t version) {
    if (srv_->tracking_settled()) return true;
    const uint64_t since = srv_->tracking_since();
    if (srv_->tracking_fence() < since) {
        if (!srv_->tracking_config_ready(version)) return false;
        srv_->tracking_raise_fence(since);
        tracking_wake_workers();
    }
    (void)tracking_none_left();
    return srv_->tracking_settled();
}

bool IoLoop::tracking_ready_soon(uint64_t version) const {
    return srv_->tracking_settled() || (srv_->tracking_fence() < srv_->tracking_since() &&
                                        srv_->tracking_config_ready(version));
}

// An EXEC with a CLIENT TRACKING child. A read after ON is tracked, so a foreign write must be
// recorded from before that read, but owners record only once they have applied the arming. Arm
// now and hold the frame until they have. False: the frame stays and is parsed again. The arming
// pass itself always holds, because this frame was parsed with the handlers of the old mode.
bool IoLoop::tracking_exec_begin(Client& client) {
    if (!clientcompat_post()) return true;
    ClimonConn& state = climon_conn_get(&client);
    if (!state.tracking_exec) {
        state.tracking_exec = true;
        const bool armed = state.tracking_on || state.tracking_draining;
        if (!armed) {
            state.tracking_draining = true;
            ++climon_local_trackers_;
            srv_->climon_set_tracking_io(self_->id(), true);
            srv_->climon_tracking_added();
            climon_refresh_armed();
        }
        state.tracking_exec_version = srv_->live_config_snapshot(self_->id()).version;
        if (!armed) {
            tracking_wake_workers();
            tracking_exec_until_ = std::max(tracking_exec_until_, state.tracking_exec_version);
            return false;
        }
    }
    if (tracking_ready(state.tracking_exec_version)) return true;
    tracking_exec_until_ = std::max(tracking_exec_until_, state.tracking_exec_version);
    return false;
}

// The EXEC retired, or never ran. Only now is its last mode the connection's mode.
void IoLoop::tracking_exec_end(Client& client) {
    ClimonConn* state = climon_conn_find(client.id());
    if (!state || !state->tracking_exec) return;
    state->tracking_exec = false;
    state->tracking_flush &= state->tracking_on;
    if (state->tracking_flush) tracking_flush_clients_ = pubsub_pass_pending_ = true;
    tracking_drained(*state);
    climon_conn_release(client.id());
}

IoLoop::ClimonStartResult IoLoop::tracking_exec_child(Client& client, Op& child, uint64_t unit) {
    if (ClimonConn* state = climon_conn_find(client.id())) state->tracking_unit = unit;
    const auto result = tracking_client_subcommand(&client, child);
    if (ClimonConn* state = climon_conn_find(client.id())) state->tracking_unit = UINT64_MAX;
    return result;
}

void IoLoop::tracking_prepare_multi(Client& client, MultiExecState& state) {
    if (!clientcompat_post()) return;
    auto* tracking = climon_conn_find(client.id());
    if (!tracking || (!tracking->tracking_on && !tracking->tracking_exec)) return;
    const auto view = multi_tracking_view(state);
    if (!view.execute) return;
    // Borrowed IO-local state for multi_tracking_visit's synchronous visitor.
    // The visitor does not retain this stack context. The mode is the one the children
    // before this one leave behind: a CLIENT TRACKING child is applied to it here and to the
    // connection only when the EXEC commits.
    struct Context {
        IoLoop* loop;
        Client* client;
        ClimonConn* tracking;
        uint64_t snapshot;
        TrackingMode mode;
        bool caching;
    } context{
        this, &client, tracking, view.snapshot, tracking_mode(tracking), tracking->caching_armed};
    const auto saved =
        std::tuple(tracking->bcast, tracking->optin, tracking->optout, tracking->caching_armed);
    multi_tracking_visit(
        state, &context, [](void* raw, Op& child, bool prebuilt, bool, bool, bool&, uint64_t unit) {
            auto& c = *static_cast<Context*>(raw);
            if (prebuilt) return;
            if (child.cmd_name().eq_icase("client") && child.argc() >= 2) {
                if (child.arg(1).eq_icase("caching") && child.argc() == 3 &&
                    ((c.mode.optin && child.arg(2).eq_icase("yes")) ||
                     (c.mode.optout && child.arg(2).eq_icase("no"))))
                    c.caching = true;
                if (child.arg(1).eq_icase("tracking") && c.tracking->tracking_exec)
                    tracking_simulate(child, c.mode, c.caching);
                return;
            }
            if (!c.mode.on) return;
            c.tracking->bcast = c.mode.bcast;
            c.tracking->optin = c.mode.optin;
            c.tracking->optout = c.mode.optout;
            // The choice lasts until EXEC ends, so every child sees it and none consumes it.
            c.tracking->caching_armed = c.caching;
            c.loop->tracking_register_read(c.client, *c.tracking, child);
            auto receipt = c.tracking->tracking_reads.find(&child);
            if (receipt == c.tracking->tracking_reads.end()) return;
            // The owner writes what it saw through the child's spec: the clock at its read, and
            // which keys a script read. The session may still count as queueing here (it ends once
            // the EXEC is published), and then the registration leaves the spec to its caller.
            child.spec = receipt->second.get();
            receipt->second->exec_child = true;
            receipt->second->unit = unit;
            receipt->second->flags |= CmdFlags::NotifySelected;
            if (c.snapshot != UINT64_MAX) child.set_read_cut(c.snapshot);
        });
    std::tie(tracking->bcast, tracking->optin, tracking->optout, tracking->caching_armed) = saved;
}

// Apply one CLIENT TRACKING child to a mode, on a copy that takes the reply. A child that will
// fail changes nothing.
void IoLoop::tracking_simulate(const Op& child, TrackingMode& mode, bool& caching) {
    Op probe;
    for (uint32_t i = 0; i < child.argc(); ++i)
        if (!probe.push_arg(child.arg(i))) throw std::bad_alloc();
    TrackingChange change;
    {
        ErrorStatsProbe metadata_only;
        if (!tracking_parse_change(mode, probe, change)) return;
    }
    if (!change.enable) {
        mode = {};
        caching = false;
        return;
    }
    mode.on = true;
    mode.bcast = change.bcast;
    mode.optin = change.optin;
    mode.optout = change.optout;
    if (change.bcast && change.prefixes.empty() &&
        std::ranges::find(mode.prefixes, "") == mode.prefixes.end())
        change.prefixes.emplace_back();
    std::ranges::move(change.prefixes, std::back_inserter(mode.prefixes));
}

void IoLoop::tracking_finish_multi(Client& client, MultiExecState& state, NotifyBatch* batch,
                                   bool retired) {
    if (!clientcompat_post()) return;
    struct End {
        IoLoop& loop;
        Client& client;
        bool retired;
        ~End() {
            if (retired) loop.tracking_exec_end(client);
        }
    } end{*this, client, retired};
    // Borrowed connection, loop and optional batch for the synchronous child visitor.
    // The calling IO retains them for the visit; this context publishes no pointers.
    struct Context {
        IoLoop* loop;
        Client* client;
        NotifyBatch* batch;
        bool committed;
    };
    const auto view = multi_tracking_view(state);
    // An attempt that is not retired is given up, whatever it has decided: its command goes on.
    const bool committed = retired && view.committed;
    if (view.ordered_io && committed) {
        // Strict publication already replayed child reads and writes in order.
        // Replaying here would emit duplicate local BCAST invalidations after
        // a younger PUBLISH (and could re-enroll an earlier child read).
        if (auto* tracking = climon_conn_find(client.id())) tracking->caching_armed = false;
        return;
    }
    Context context{this, &client, batch, committed};
    multi_tracking_visit(
        state, &context,
        [](void* raw, Op& child, bool, bool io_local, bool acl, bool& effect_done, uint64_t order) {
            auto& c = *static_cast<Context*>(raw);
            if (c.committed) notify_tracking_multi_writes(*c.loop, c.batch, c.client->id(), order);
            if (c.committed && io_local && !effect_done && child.cmd_name().eq_icase("client") &&
                c.loop->tracking_exec_child(*c.client, child, order) == ClimonStartResult::Sync)
                effect_done = true;
            if (c.committed && io_local && acl && !effect_done) {
                acl_command_entry(*c.loop, *c.client, child);
                effect_done = true;
            }
            // ACL WHOAMI behind them shows the new user.
            if (c.committed && io_local && !effect_done &&
                (child.cmd_name().eq_icase("auth") || child.cmd_name().eq_icase("hello"))) {
                command_set_local_context(c.client, c.loop->self_);
                child.spec->handler(c.loop->srv_->shard(0), child);
                command_set_local_context(nullptr, nullptr);
                effect_done = true;
            }
            c.loop->tracking_retire_exec_read(*c.client, child, c.batch, order, c.committed);
        });
    if (retired)  // whatever the outcome, EXEC ends the CACHING choice
        if (auto* tracking = climon_conn_find(client.id())) tracking->caching_armed = false;
}

void IoLoop::tracking_retire_exec_read(Client& client, Op& op, NotifyBatch* batch, uint64_t order,
                                       bool committed) {
    auto* state = climon_conn_find(client.id());
    if (!state) return;
    auto found = state->tracking_reads.find(&op);
    if (found == state->tracking_reads.end()) return;
    TrackingRead& read = *found->second;
    read.exec_child = true;
    // An internal EXEC retry abandons only this attempt's memberships.
    // OFF/RESET instead cancel every receipt before them.
    if (!committed && !read.canceled) tracking_release_read(*state, read);
    if (!read.canceled)
        for (size_t i = 0; i < read.keys.size(); ++i) {
            auto& key = read.keys[i];
            const std::string_view name = key.name();
            const uint64_t own = notify_tracking_read_stamp(
                batch, Slice(name.data(), static_cast<uint32_t>(name.size()), op.physical_db),
                order, read.script_reads.empty() ? 0 : read.script_reads[i]);
            key.stamp = own ? own : read.cells[key.cell].observed;
        }
    // The transaction still uses the child's registry spec while assembling
    // replies and recording timing; its tracking receipt ends here.
    op.spec = read.original;
    tracking_retire_read(client, op);
}

// Reserve ordered keyspace/keyevent publications before an EXEC subscription change.
// multi_exec_io_commands calls on the connection IO after owner completion; batch is
// borrowed from its acquire-loaded transaction pointer. Consume selected route bits,
// retaining tracking records/certificates for ordinary EXEC retirement. A null batch
// or no selected records yields no chain. Allocation failure consumes those routes and
// counts drops without waiting. The returned shared_ptr owns a reservation accounted by
// Server's relaxed fetch_add/fetch_sub; it does not itself publish the chain to recipients.
// Owners have completed, so the batch is immutable except for these IO-owned route bits;
// that makes the unsynchronized routes updates safe.
// It comes behind the earlier events of its connection, and takes a share in the unit of the EXEC.
[[gnu::noinline]] std::shared_ptr<PubSubNotificationChain> notify_multi_before(Client& client,
                                                                               Server& server,
                                                                               NotifyBatch* batch,
                                                                               uint64_t order) {
    if (!batch || batch == notify_lost_batch()) return {};
    constexpr uint32_t routes = NotifyBatch::kEvents;
    const auto records = batch->before(order);
    const auto selected = [](const auto* r) { return (r->routes & routes) != 0; };
    if (std::none_of(records.begin(), records.end(), selected)) return {};
    std::shared_ptr<PubSubNotificationChain> chain;
    try {
        auto building = std::make_shared<PubSubNotificationChain>();
        building->items.reserve(records.size() * 2);
        for (const auto* record : records) {
            for (uint8_t route = 0; route < 2; ++route) {
                std::string channel, message;
                if (!notify_make_publication(record->db, record->routes, route, record->event,
                                             record->key, channel, message))
                    continue;
                building->items.push_back(
                    PubSubNotificationItem{std::move(channel), std::move(message)});
            }
        }
        chain = notify_reserve_chain(server, std::move(building), batch->turn);
        if (chain) notify_behind_connection(client, *chain);
    } catch (const std::bad_alloc&) {
        // Match normal notification retirement's bounded best-effort policy.
    }
    for (auto* record : records) {
        if (!selected(record)) continue;
        if (!chain)
            server.notify_event_dropped(
                1, notify_event_bytes(record->db, record->routes, record->event, record->key));
        record->routes &= ~routes;
    }
    return chain;
}

}  // namespace tomo
