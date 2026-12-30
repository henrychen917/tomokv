// IO-private. Capacity describes physical room including self. A priority
// floor never touches a queue ceiling, nor can it prevent a holder posting.
struct CapacityWaiter {
    Client* client;
    uint64_t frame;
    uint64_t end;
    uint32_t bytes;
    uint32_t map_epoch;
    uint64_t route;
    uint64_t controls;
    TaskDemand demand;
    bool local, move;
    atomic_window::Wait credit;
    bool owed = false, begun = false;
};
std::list<CapacityWaiter> capacity_waiters_;
CapacityWaiter* capacity_turn_ = nullptr;
bool capacity_cancelled_ = false;
// A walk over the whole line finds these out for the next one: whether a frame waits for anything
// but room in the window, and whether one is owed its turn.
bool capacity_mixed_ = false, capacity_carried_ = false;
Client* capacity_refused_ = nullptr;

bool capacity_changed(const CapacityWaiter& head) const {
    return head.route != srv_->lb_epoch() || head.controls != srv_->dispatch_version() ||
           head.map_epoch != DatabaseMap::Read(srv_->databases()).epoch();
}

// Change the counts at the list operation itself, including a change of reason on retry
// and a cancellation whose list node cannot go until the end of the walk.
void capacity_credit(CapacityWaiter& head, atomic_window::Wait need = atomic_window::Wait::None) {
    auto& line = self_->atomic_admission_state().queued;
    line.change(std::exchange(head.credit, need), need);
}

// A resumed move still needs a visit to notice cancellation.
static bool capacity_only_room(const CapacityWaiter& head) {
    return head.credit != atomic_window::Wait::None && !head.move;
}

// Only a whole, oldest non-overlapping vector establishes a floor. An
// overlapping younger request may still use genuine surplus on every lane.
void capacity_protect(const CapacityWaiter& head) {
    if (head.demand.empty()) return;
    auto& floor = self_->task_line().fresh;
    for (uint32_t i = 0; i < srv_->nthreads(); ++i)
        if (head.demand.count[i] && floor.count[i]) return;
    for (uint32_t i = 0; i < srv_->nthreads(); ++i)
        if (auto n = head.demand.count[i]) floor.count[i] = n;
}

// Subscribe to the first missing physical threshold. Changes of an older
// claimant are handled on this same producer's next ordered sweep.
bool capacity_fits(const CapacityWaiter& head) {
    if (head.local && !fused_executor_->local_read_lane_has_room()) return false;
    if (head.demand.empty()) return true;
    for (uint32_t i = 0; i < srv_->nthreads(); ++i) {
        const uint32_t n = head.demand.count[i];
        if (!n) continue;
        auto& dst = srv_->thread(i);
        if (self_->fresh_task_slots(dst) >= n) continue;
        auto& line = self_->task_line();
        const uint32_t wanted = n + line.floor(i);
        if (wanted > dst.task_capacity(self_->id()) || !self_->await_task_room(dst, wanted))
            return false;
    }
    return true;
}

[[gnu::cold, gnu::noinline]] void capacity_wait_join(
    Client* c, bool local = false, bool move = false,
    atomic_window::Wait credit = atomic_window::Wait::None) {
    auto demand = std::exchange(self_->task_line().refused, TaskDemand{});
    capacity_refused_ = c;
    const auto frame = c->rob().dispatch_id();
    // The active walk can clear atomic_backpressure between ordered
    // visits. Remember what was refused independently of that hint.
    if (demand.empty() && (c->atomic_backpressure() || move)) credit = atomic_window::Wait::Group;
    if (c->capacity_wait()) {
        if (capacity_turn_ && capacity_turn_->client == c) {
            auto& head = *capacity_turn_;
            head.frame = frame;
            head.map_epoch = DatabaseMap::Read(srv_->databases()).epoch();
            head.route = srv_->lb_epoch();
            head.controls = srv_->dispatch_version();
            head.demand = demand;
            head.local = local;
            head.move = move;
            capacity_credit(head, credit);
            capacity_mixed_ |= !capacity_only_room(head);
        }
        return;
    }
    try {
        capacity_waiters_.push_back({c, frame, frame + kRobWindow - c->rob().in_flight(),
                                     c->rlen() - c->rpos(), DatabaseMap::Read(srv_->databases()).epoch(),
                                     srv_->lb_epoch(),
                                     srv_->dispatch_version(), demand, local, move, atomic_window::Wait::None});
    } catch (const std::bad_alloc&) {
        return;
    }
    c->set_capacity_wait(true);
    auto& head = capacity_waiters_.back();
    capacity_credit(head, credit);
    capacity_mixed_ |= !capacity_only_room(head);
    // A save or the log can keep groups out at any limit. A refused read only needs room.
    if (credit != atomic_window::Wait::None) {
        auto& climb = srv_->window_climb();
        if (climb.due_ns.load(std::memory_order_relaxed) == climb.never &&
            (credit == atomic_window::Wait::Read || !srv_->group_barred(self_->id())) &&
            !srv_->atomic_window_room(self_->id()))
            climb.held_back(now_ns(), self_->window_patience().took_ns.load(std::memory_order_relaxed));
    }
    // A pop between the failing append and subscription is itself a ready
    // edge. Do not let an idle producer wait for a second pop.
    if (!head.demand.empty()) {
        if (capacity_fits(head)) self_->task_line().changed.store(true, std::memory_order_release);
        capacity_protect(head);
    }
    auto& joins = self_->capacity_waits();
    joins.store(joins.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

[[gnu::cold, gnu::noinline]] void capacity_wait_forget(Client* c) {
    if (auto* pass = pass_requests_local; pass && !pass->paused.empty())
        pass->paused.erase(c);
    if (!c->capacity_wait()) return;
    c->set_capacity_wait(false);
    for (auto it = capacity_waiters_.begin(); it != capacity_waiters_.end(); ++it) {
        if (it->client != c) continue;
        capacity_credit(*it);
        // A parser callback may close another client (including the next
        // member). Keep its list node until the ordered visit has finished.
        if (capacity_turn_ && capacity_turn_ != &*it) {
            it->client = nullptr;
            capacity_cancelled_ = true;
            self_->signal_task_room(nullptr);
            return;
        }
        const bool executing = capacity_turn_ == &*it;
        if (executing) capacity_turn_ = nullptr;
        capacity_waiters_.erase(it);
        if (!executing) {
            self_->task_line().fresh = {};
            for (auto& waiter : capacity_waiters_)
                if (waiter.client && !waiter.client->parse_backpressure() && !capacity_changed(waiter))
                    capacity_protect(waiter);
            if (!capacity_waiters_.empty())
                self_->task_line().changed.store(true, std::memory_order_release);
        }
        return;
    }
}

// The blocked phase owns its existing ROB slot. A new move or remap has
// no parser bytes; it takes a turn on the same line as buffered frames.
bool capacity_resume_move(Client* c) {
    if (c->capacity_wait() && (!capacity_turn_ || capacity_turn_->client != c)) return false;
    auto& line = self_->task_line();
    line.move_credit = false;
    if (blocking_resume_move(*srv_, *self_, ring_, *c, scatter_pool_)) return true;
    if (line.move_credit || !line.refused.empty()) capacity_wait_join(c, false, true);
    return false;
}
