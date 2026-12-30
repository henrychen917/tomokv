// IoLoop end-of-stream admission and retirement for FIN/EOF paths. The connection's IO owner
// maintains deferred timers and synthetic receive holds. A half-closed peer still gets every
// complete buffered frame run and every reply sent, however slowly it reads. Like any other slow
// reader it ends by its own reset, `timeout`, an output limit or a failed send, not by a clock
// of this file's own. Ordinary receives never enter this file.

#include "io_loop.h"

namespace tomo {

bool IoLoop::receive_eof_pending(const Client* client) const {
    for (const auto& timer : deferred_timers_)
        if (timer.client == client && (timer.kind == DeferredTimerKind::ReceiveFin ||
                                       timer.kind == DeferredTimerKind::ReceiveEof))
            return true;
    return false;
}

// end-of-stream timer. A connection with consumed input and idle work closes through its
// own timer pass during the drain (a ReceiveFin keeps reading, so late input is seen on a
// later pass), and a pinned close keeps its approved refusal. Unconsumed input, or work

// Cold close guard shared by transport failures and the EOF timer. This state belongs
// exclusively to the connection IO owner; it changes no shard or published object.
bool IoLoop::receive_tls_draining(Client* client) {
    TlsConn* tls = tls_slot_conn(client);
    if (!tls || !tls->input_ended || !receive_eof_pending(client) || client->closing())
        return false;
    if (client->blocked()) {
        bool control_pending = false;
        for (const auto& timer : deferred_timers_)
            if (timer.client == client && (timer.kind == DeferredTimerKind::DebugSleepOk ||
                                           timer.kind == DeferredTimerKind::TrackingOn)) {
                control_pending = true;
                break;
            }
        if (!control_pending) return false;
    }
    if (!client->rob().quiesced()) return true;
    Op probe;
    probe.reset();
    if (client->has_frame()) return true;
    uint32_t position = client->rpos();
    const char* error = nullptr;
    ParseResult result;
    bool skipped_empty = false;
    do {
        result = resp_parse_limited(client->rbuf(), client->rlen(), position, probe, &error,
                                    1024 * 1024, proto_max_bulk_len_);
        skipped_empty |= result == ParseResult::Empty;
    } while (result == ParseResult::Empty && position < client->rlen());
    if (skipped_empty && result == ParseResult::Ok)
        srv_->note_txn(self_->id(), TxnCounter::TlsEmptyDrainGuards);
    return result == ParseResult::Ok;
}

void IoLoop::receive_tls_end(Client* client) {
    TlsConn* tls = tls_slot_conn(client);
    if (!tls || client->closing() || client->dead()) return;
    if (!tls->input_ended) {
        tls->input_ended = true;
        self_->sig().tls_input_drains++;
    }
    receive_fin(client, true);
}

void IoLoop::receive_fin(Client* client, bool input_ended) {
    if (__builtin_expect(script_busy_active_, false)) {
        if (client == script_busy_client_) return;
        for (auto& event : script_busy_ends_) {
            if (event.first != client) continue;
            event.second |= input_ended;
            client->set_recv_armed(true);
            return;
        }
        script_busy_ends_.emplace_back(client, input_ended);
        client->set_recv_armed(true);
        mark_active(client);
        return;
    }
    if (client->dead() || client->closing()) return;
    // complete buffered input waits for admission, while a planned client with pending EOF is
    // not transferable. Refuse before the five-second deadline so rollback can resume draining.
    // After commit, boundary_session_close_held records no refusal and the timer resumes at Idle.
    for (auto& timer : deferred_timers_) {
        if (timer.client != client || (timer.kind != DeferredTimerKind::ReceiveFin &&
                                       timer.kind != DeferredTimerKind::ReceiveEof))
            continue;
        if (input_ended) timer.kind = DeferredTimerKind::ReceiveEof;
        client->set_recv_armed(timer.kind == DeferredTimerKind::ReceiveEof);
        mark_active(client);
        return;
    }
    try {
        append_client_timer(DeferredTimer{
            client,
            0,
            0,
            0,
            {},
            input_ended ? DeferredTimerKind::ReceiveEof : DeferredTimerKind::ReceiveFin});
    } catch (const std::bad_alloc&) {
        // recv(0) already released the kernel pin. A handoff rollback may have
        // left a synthetic hold which cannot outlive this failed insertion.
        if (input_ended) client->set_recv_armed(false);
        // epoll receives can run inside the active-set walk.
        if (epoll_)
            epoll_request_close(client);
        else
            close_client(client);
        return;
    }
    client->set_recv_armed(input_ended);
    mark_active(client);
}

void IoLoop::receive_eof_forget(Client* client) {
    for (size_t i = 0; i < deferred_timers_.size();) {
        const auto& timer = deferred_timers_[i];
        if (timer.client != client || (timer.kind != DeferredTimerKind::ReceiveFin &&
                                       timer.kind != DeferredTimerKind::ReceiveEof)) {
            ++i;
            continue;
        }
        if (timer.kind == DeferredTimerKind::ReceiveEof) {
            // A poll of the socket names the connection until its completion.
            const TlsConn* tls = epoll_ ? nullptr : tls_slot_conn(client);
            client->set_recv_armed(tls && tls->any_poll_armed());
        }
        deferred_timers_[i] = deferred_timers_.back();
        deferred_timers_.pop_back();
    }
}

// Contract: The IO owner's deferred-timer pass supplies a valid FIN/EOF timer index. Inspect
// local buffered input and the ROB's quiescence, preserving normal admission for complete
// frames and synchronous DEBUG SLEEP/TRACKING continuations. Closure removes the timer,
// releases its synthetic receive hold and returns true; false keeps it for another pass, which
// a completion, a sent reply or a writable edge brings. This function performs no separate
// cross-thread publication. The time of the pass decides nothing here.
bool IoLoop::receive_eof_pass(size_t index, uint64_t) {
    Client* client = deferred_timers_[index].client;
    const bool ended = deferred_timers_[index].kind == DeferredTimerKind::ReceiveEof;
    if (client->closing()) {  // QUIT came before the FIN: closing_client_ready finishes it
        receive_eof_forget(client);
        mark_active(client);
        return true;
    }
    bool input_drained = !client->has_input();
    if (ended && !input_drained && !client->has_frame() && client->rob().quiesced() &&
        !client->scatter_barrier() && !client->parse_backpressure()) {
        // A truncated final frame has no future producer. Inspect a temporary
        // parse, leaving the live continuation untouched. Complete frames still
        Op probe;
        probe.reset();
        uint32_t position = client->rpos();
        const char* error = nullptr;
        input_drained =
            resp_parse_limited(client->rbuf(), client->rlen(), position, probe, &error, 1024 * 1024,
                               proto_max_bulk_len_) == ParseResult::Incomplete;
    }
    const bool drained = ended && input_drained && client->rob().quiesced() &&
                         client->nothing_to_write() && !client->send_inflight() &&
                         !client->serve_pending();
    // DEBUG SLEEP and CLIENT TRACKING ON are synchronous commands whose owner acknowledgements
    // use a timer, not a blocked list/stream wait. EOF cannot cancel their buffered suffix.
    bool control_pending = false;
    if (client->blocked()) {
        for (const auto& pending : deferred_timers_)
            if (pending.client == client && (pending.kind == DeferredTimerKind::DebugSleepOk ||
                                             pending.kind == DeferredTimerKind::TrackingOn)) {
                control_pending = true;
                break;
            }
    }
    // Accepted frames can still await a ROB slot.
    if (receive_tls_draining(client)) {
        mark_active(client);
        return false;
    }
    // A TLS connection that failed cannot send what is left.
    if (const TlsConn* tls = tls_slot_conn(client); tls && tls->failed()) {
        receive_eof_forget(client);
        close_client(client);
        if (epoll_) (void)wb_.take_send_failure();
        return true;
    }
    if (client->blocked() && !control_pending) {
        // Nobody is left to wait for a blocked command: Redis drops it with the connection. The
        // replies to the commands before it are complete, so they still go out.
        receive_eof_forget(client);
        client->mark_closing();
        if (deferred_timer_cancel(client)) enqueue_serve(client);
        if (client->blocked() && blocking_cancel_client(*srv_, *self_, ring_, *client))
            enqueue_serve(client);
        mark_active(client);
        return true;
    }
    if (drained) {
        receive_eof_forget(client);
        close_client(client, tls_slot_conn(client));
        if (epoll_) (void)wb_.take_send_failure();
        return true;
    }
    // A FIN edge can contain a short positive read. Only an actual recv(0)
    // closes admission; until then force another attempt without needing an edge.
    client->set_recv_armed(ended);
    if (!ended || client->has_input()) mark_active(client);
    return false;
}
}  // namespace tomo
