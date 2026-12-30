// Included inside IoLoop. Only the line may retry an enrolled head, even
// when a new receive, completion or active walk also visits the connection.
#include "admission_line.inc"

// After arm_blocked, subscribe once even if fresh and published work
// both wait. A replacement needs the snapshot bit clear, even when the
// ordinary credit pool is exhausted or a census barrier is still raised.
bool capacity_credit_ready() {
    const auto& local = self_->atomic_admission_state();
    if (!local.credit_wait && !local.queued && !multi_barrier_) return false;
    return srv_->atomic_credit_wait_arm(self_->id()) ||
           (multi_barrier_ && !srv_->txn_retry_held());
}

// What came while a frame waited goes along with it, as if it had come at once. A batch that arrives
// in two pieces would otherwise wait twice, because its second piece has to queue behind everyone.
void capacity_take_along(CapacityWaiter& head, PassRequests* pass) {
    Client* c = head.client;
    PassRequests::Gate* gate = nullptr;
    if (pass)
        if (auto it = pass->paused.find(c); it != pass->paused.end() &&
            it->second.client_id == c->id() && it->second.dispatch == head.frame) gate = &it->second;
    if (gate && gate->window_open) return;  // a visit that was interrupted
    head.bytes = c->rlen() - c->rpos();
    head.end = head.frame + kRobWindow - c->rob().in_flight();
    if (gate) {
        gate->bytes = head.bytes;
        gate->end = head.end;
    }
}

template <class Parse>
[[gnu::cold, gnu::noinline]] uint32_t capacity_wait_retry(Parse&& parse) {
    uint32_t work = 0;
    self_->task_line().fresh = {};
    auto* pass = pass_requests_local;
    // Preserve the list's resource order while draining a finite cohort.
    // A ready head that re-refuses cannot take another turn ahead of the
    // unvisited tail. Later joins do not lengthen an inherited cohort.
    const bool carried = std::exchange(capacity_carried_, false) && pass &&
                         std::any_of(capacity_waiters_.begin(), capacity_waiters_.end(),
                                     [](const auto& h) { return h.owed; });
    const auto io = self_->id();
    auto& local = self_->atomic_admission_state();
    // Skip barred groups for this walk, leaving their order intact. Every actual group
    // admission checks again. A change during the walk is also seen before parking.
    const bool barred = local.queued.groups && srv_->group_barred(io);
    bool shut = !srv_->atomic_window_room(io) && !srv_->atomic_window_patience(io);
    bool whole = true;
    std::optional<Server::DispatchPass> controls;  // taken once for all turns, as in the active walk
    auto cursor = capacity_waiters_.begin();
    for (size_t left = capacity_waiters_.size(); left && cursor != capacity_waiters_.end(); --left) {
        if (!carried && !capacity_mixed_ && (shut || !local.queued.eligible(barred))) {
            whole = false;
            break;
        }
        auto it = cursor++;
        auto& head = *it;
        const bool owed = std::exchange(head.owed, false);
        Client* c = head.client;
        if (!c) { capacity_waiters_.erase(it); continue; }
        if (capacity_only_room(head) &&
            (shut || !atomic_window::Line::eligible(head.credit, barred)))
            continue;
        const bool gone = head.move ? !c->blocked() : (!c->has_input() || c->scatter_barrier());
        if (c->closing() || gone || head.frame != c->rob().dispatch_id()) {
            capacity_credit(head);
            capacity_waiters_.erase(it);
            c->set_capacity_wait(false);
            mark_active(c);  // the walk may have left it to this line
            continue;
        }
        // The seal that had stopped this frame is over. The walk would find that out behind this
        // visit, and then nothing brings this worker back for the frame.
        if (c->boundary_backpressure() && !srv_->handoff_sealed(io) && !boundary_dispatch_paused())
            c->set_boundary_backpressure(false);
        if (c->atomic_backpressure()) script_window_resume(*srv_, scatter_pool_, io, *c);
        if (c->parse_backpressure()) continue;  // a script or cut can still be waiting
        if (!capacity_changed(head) && !capacity_fits(head)) {
            capacity_protect(head);
            continue;
        }
        if (pass) {
            if ((carried && !owed) || pass->full()) {
                head.owed = !carried || owed;
                capacity_carried_ |= head.owed;
                if (atomic_window::Line::eligible(head.credit, barred)) shut = true;
                ++pass->skipped;
                capacity_protect(head);
                self_->task_line().changed.store(true, std::memory_order_release);
                continue;
            }
            ++pass->wait_visits;
            pass->retried.insert(c);
            pass->retrying = true;
        }
        if (controls) controls->renew();
        else controls.emplace(*srv_, io);
        if (!std::exchange(head.begun, true)) capacity_take_along(head, pass);
        capacity_turn_ = &head;
        capacity_refused_ = nullptr;
        // A rise in the middle of the walk belongs to the first skipped waiter.
        local.turn = !shut;
        const auto before = c->rpos();
        if (head.move) {
            if (capacity_resume_move(c)) {
                enqueue_serve(c);
                ++work;
            }
        } else parse(c);
        local.turn = false;
        shut = shut || !srv_->atomic_window_room(io);
        if (pass) pass->retrying = false;
        // A protocol error can unlink and close the current member.
        if (!capacity_turn_) continue;
        capacity_turn_ = nullptr;
        const auto bytes = c->rpos() - before;
        const bool advanced = bytes || c->rob().dispatch_id() != head.frame;
        work += advanced;
        head.bytes -= std::min(head.bytes, bytes);
        mark_active(c);
        if (capacity_refused_ == c) {
            if (!head.demand.empty()) {
                if (capacity_fits(head))
                    self_->task_line().changed.store(true, std::memory_order_release);
                capacity_protect(head);
            }
            continue;
        }
        // Stopped by a sealed shard, not by a turn that was used up. The frame is pinned, and its
        // place in line is kept.
        if (c->boundary_backpressure() && srv_->handoff_sealed(io) && c->has_frame() &&
            id_before(c->rob().dispatch_id(), head.end)) {
            head.frame = c->rob().dispatch_id();
            head.demand = {};
            capacity_credit(head);
            capacity_mixed_ = true;
            continue;
        }
        if (advanced && head.bytes && id_before(c->rob().dispatch_id(), head.end) &&
            !c->parse_backpressure() && !c->scatter_barrier() && !c->rob().full()) {
            // A parser batch boundary interrupts, but does not extend, the visit.
            head.frame = c->rob().dispatch_id();
            head.demand = {};
            capacity_credit(head);
            capacity_mixed_ = true;
            continue;
        }
        capacity_credit(head);
        capacity_waiters_.erase(it);
        c->set_capacity_wait(false);
    }
    if (capacity_cancelled_) {
        capacity_waiters_.remove_if([](const auto& head) { return !head.client; });
        capacity_cancelled_ = false;
    }
    capacity_refused_ = nullptr;
    if (whole && capacity_mixed_)
        capacity_mixed_ = std::any_of(capacity_waiters_.begin(), capacity_waiters_.end(),
                                      [](const auto& h) { return !capacity_only_room(h); });
    return work;
}
