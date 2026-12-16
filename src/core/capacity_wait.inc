// BUGS9: ordered retry of frames refused for shared capacity. Included at the end of IoLoop's
// class body (its members are appended there, so every existing IoLoop offset stays fixed).
//
// Why. A frame refused by a full owner inbox (the plain scatter arm's room check,
// dispatch_atomic_scatter, the ordinary post) or by a full atomic window stays unconsumed in its
// connection's read buffer, and was retried only at that connection's next visit of the active
// set. Every IO pass parses the fresh frames of its receive completions (epoll readiness) first,
// and those took the inbox room the previous pass's owner turns had freed and the credits its
// retirements had returned. Under whole-pipeline multi-key bursts the connections whose clients
// kept sending cycled through that capacity, while a connection that had lost once (its whole
// pipeline buffered, nothing in flight, its client waiting for replies) was refused on every
// visit: up to 10 s in the bugs9 diagnostic (docs/fix/bugs9: 64 connections on 2 IO threads,
// pipelines of 32 MSET frames of 32 keys; full window at --atomic 1, full inboxes at --atomic 0;
// io_uring and epoll alike).
//
// What. Arrival order among the refused: a connection joins this IO's FIFO when a frame of it is
// refused for capacity, and every pass retries the members, oldest first, BEFORE that pass's
// receive completions parse anything. A member refused again keeps its place and ends the retry
// (the room is gone and the members behind it would only be refused too); any other outcome
// (dispatched up to its batch, no complete frame, closing, held for another reason) leaves the
// FIFO, and its later frames compete as before. A member held by the full window keeps its place
// too. The FIFO orders one IO; the window is shared by every IO, whose fresh frames could still
// take each freed credit first, so the window refusals also need the full-window waiver
// (Server::atomic_admit_over: a connection that holds no admitted group is admitted above a full
// window, overshoot bounded by the limit). It applies on every admission path that serves a
// connection (scatter groups, scripts, resumed blocking moves, EXEC, FLUSH): a waiver for some
// paths only kept the window above its limit and starved the others (blockwake f8: a resumed
// BLMOVE behind MSET hogs). Only the order in which refused frames are parsed and admitted
// changes, never what a command does. Cost: one predicted-false test per pass; the rest runs only
// after a refusal. A close or a migration takes the connection out first (capacity_wait_forget),
// so every member is a live connection of this IO.

// The default engine gives buffered MSETs a chance to use normal credits
// before borrowing. Timestamp the FIFO entry once, including an initial
// refusal with older groups in flight. A retry can become waiver-eligible
// when those retire. Keep the timestamp off the Client's routing line.
struct CapacityWaiter {
    Client* client;
#if !TOMO_STRICT_BUILD
    uint64_t joined_us;
#endif
};
std::deque<CapacityWaiter> capacity_waiters_;
Client* capacity_refused_ = nullptr;  // cleared before each FIFO parse

[[gnu::cold, gnu::noinline]] void capacity_wait_join(Client* c) {
    capacity_refused_ = c;
    if (c->capacity_wait()) return;
    try {
#if TOMO_STRICT_BUILD
        capacity_waiters_.push_back({c});
#else
        capacity_waiters_.push_back({c, wb_clock_.now_us});
#endif
    } catch (const std::bad_alloc&) {
        c->retry_batch();  // no FIFO entry to wake this hold
        return;  // still retried at its active visits, as before
    }
    c->set_capacity_wait(true);
    // A lost credit CAS can request a batch retry while there is still
    // room. Keep INFO's BUGS9 witness specific to observed capacity pressure.
    if (c->batch_wait() && srv_->atomic_credit_pool()) return;
    auto& joins = self_->atomic_admission_state().capacity_waits;
    joins.store(joins.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}
[[gnu::cold, gnu::noinline]] void capacity_wait_forget(Client* c) {
    if (!c->capacity_wait()) return;
    c->set_capacity_wait(false);
    for (auto it = capacity_waiters_.begin(); it != capacity_waiters_.end(); ++it)
        if (it->client == c) {
            capacity_waiters_.erase(it);
            break;
        }
}
bool capacity_wait_window_held(Client* c) const {
    if (!c->atomic_backpressure() || srv_->atomic_can_admit(self_->id())) return false;
#if TOMO_STRICT_BUILD
    if (c->strict_order_parked()) return false;  // its own order, not the window
#endif
    return true;
}
#if !TOMO_STRICT_BUILD
// One normal window turns over in ~0.75 ms at 1.37M groups/s. Allow
// several turnovers, using the monotonic IO pass cut, never a sleep in
// the parser. A blocked head must not extend another connection's wait.
static constexpr uint32_t kBatchGraceUs = 4'000;
void capacity_batch_resume() {
    if (capacity_waiters_.empty()) return;
    const bool room = srv_->atomic_can_admit(self_->id());
    if (!room && wb_clock_.now_us - capacity_waiters_.front().joined_us < kBatchGraceUs) return;
    // Join times are ordered. Only the unexpired suffix can still defer.
    for (auto it = capacity_waiters_.rbegin();
         it != capacity_waiters_.rend() && !it->client->capacity_expired(); ++it) {
        if (wb_clock_.now_us - it->joined_us >= kBatchGraceUs)
            it->client->expire_capacity_wait();
        else if (room && it->client->batch_wait())
            it->client->retry_batch();
    }
}
// The pre-park sweep resets credit_wait. Publish again for a buffered
// MSET and cap the park at the earliest deadline, even behind a blocked
// head. atomic_credit_wait_arm rechecks for room after arming the wake.
[[gnu::cold, gnu::noinline]] void capacity_batch_park() {
    for (const auto& waiter : capacity_waiters_) {
        if (!waiter.client->batch_wait()) continue;
        self_->atomic_admission_state().credit_wait = true;
        const uint64_t age = wb_clock_.now_us - waiter.joined_us;
        wb_clock_.defer_for(age < kBatchGraceUs ? kBatchGraceUs - age : 0);
        break;
    }
}
#endif
// Parse is the caller's parser entry (run_loop passes parse_entry; its R7 copy r7_parse_entry).
template <class Parse>
[[gnu::cold, gnu::noinline]] uint32_t capacity_wait_retry(Parse&& parse) {
    uint32_t work = 0;
#if !TOMO_STRICT_BUILD
    capacity_batch_resume();
#endif
    for (size_t visits = capacity_waiters_.size(); visits && !capacity_waiters_.empty(); --visits) {
        Client* c = capacity_waiters_.front().client;
        if (!c->closing() && c->rpos() < c->rlen() && !c->scatter_barrier()) {
#if !TOMO_STRICT_BUILD
            if (c->batch_wait()) break;  // still full, grace remains: keep first claim
#endif
            if (c->atomic_backpressure()) {
                script_window_resume(*srv_, scatter_pool_, self_->id(), *c);
                if (capacity_wait_window_held(c)) break;  // keeps its place
            }
            if (!c->parse_backpressure()) {
                capacity_refused_ = nullptr;
                const uint32_t rpos = c->rpos();
                parse(c);
                if (c->rpos() != rpos) work++;
                // A protocol error can close it inside the parse; the close already forgot it.
                if (capacity_waiters_.empty() || capacity_waiters_.front().client != c) continue;
                mark_active(c);
                if (capacity_refused_ == c) break;  // refused again: keeps its place
            }
        }
        capacity_waiters_.pop_front();
        c->set_capacity_wait(false);
    }
    capacity_refused_ = nullptr;
    return work;
}
