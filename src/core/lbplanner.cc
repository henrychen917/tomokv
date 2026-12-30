// The balancer's side of the server: the giver decides at the end of its own passes (pull.h), and the taker begins a
// decided move of connections, at the end of a pass or before it sleeps.
#include "server.h"
#include "signal_doorbell.h"
#include "io_loop.h"
#include "../cmd/info_stats.h"
#include "../net/napi.h"
#include <tuple>

namespace tomo {
void Server::pull_pass(void* context, unsigned tid, const pull::Snapshot& s) {
    PullHost host{*static_cast<Server*>(context), tid};
    host.srv.shard_pulls()->pass(host, tid, s);
}

void Server::pull_idle(unsigned tid, const pull::Snapshot& s) {
    PullHost host{*this, tid};
    shard_pulls()->idle(host, tid, s);
}

bool Server::PullHost::install(const pull::Proposal& proposal) {
    std::string unused;
    return srv.handoff_install(proposal.sid, proposal.to, unused, &proposal);
}

// Called on the giver, for its own connections: who they are and how many commands each has sent so far. Twice per
// decided move of connections, never per look. A connection that is busy at this moment is counted like any other:
// the transfer waits until its replies are out (drain_client_request).
void Server::PullHost::census(unsigned id, std::vector<pull::Census>& out) {
    out.clear();
    auto& owner = srv.thread(id);
    auto* io = static_cast<IoLoop*>(owner.client_io_context());
    if (!io) return;
    try {
        for (Client* c : owner.clients()) {
            if (c->dead() || c->closing() || c->ifid_thread() != id || !c->migration_admissible() ||
                io->find_client_migration(c))
                continue;
            out.push_back({c->id(), c->rob().dispatch_id(), c});
        }
    } catch (const std::bad_alloc&) {
        out.clear();
    }
}

// The row comes from the count that this very look has just made, so its Client is alive. The kernel knows on which core
// the last packet of a connection arrived.
bool Server::PullHost::at_home(unsigned id, const pull::Connections::Item& row) const {
    return napi_locality(id,
                         napi_incoming(static_cast<const Client*>(row.client)->fd(), true).cpu) ==
           NapiLocality::Exact;
}

bool Server::PullHost::homed(const pull::Connections::Item& row) {
    return static_cast<const Client*>(row.client)->homed();
}

bool Server::PullHost::install_clients(const pull::Proposal& p, const pull::Connections& bid) {
    return srv.lb_controller_tick(observer, p, bid);
}

// Runs on the destination, which reserves the room before anything is
// published. Nothing crosses the edge on a failed reservation.
bool Server::/* TOMO_TOOL_BIND lb_controller_tick */ lb_controller_tick(
    uint32_t observer, const pull::Proposal& p, const pull::Connections& bid) {
    PullHost host{*this, observer};
    if (observer != p.to || !lb_plan_ || !p.count || p.count != bid.count ||
        p.count > bid.order.size() || p.from >= nthreads() || p.to >= nthreads() ||
        p.from == p.to || !p.client || p.client != bid.order.front().id || p.gain <= p.price ||
        !p.allowance || !shard_pulls()->current(p, host))
        return false;
    if (!thread(p.to).prepare_client_capacity(p.count)) return false;
    std::unique_lock lock(shape_transition_mu_, std::try_to_lock);
    if (!lock || placement_transition_active() || cfgfix_control_busy(*this) ||
        snapshot_.in_progress() || loading() || aof_.holding_replies() || aof_.failed() ||
        signal_shutdown_pending() || shutting_down().load(std::memory_order_relaxed) ||
        !shard_pulls()->current(p, host))
        return false;
    auto& plan = *lb_plan_;
    // As with DEBUG, exclude a reader left over from a lifted drain.
    lb_stage_.store(LbStage::PlanReady, std::memory_order_seq_cst);
    if (plan.client_readers.load(std::memory_order_seq_cst)) {
        lb_publish_idle();
        return false;
    }
    try {
        plan.bundle.clear();
        plan.bundle.reserve(p.count);
        for (unsigned i = 0; i < p.count; ++i) plan.bundle.push_back(bid.order[i].id);
    } catch (const std::bad_alloc&) {
        lb_publish_idle();
        return false;
    }
    lb_coordinator_ = p.to;
    const auto epoch = lb_epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
    lb_client_move_ = {p.client, p.from, p.to, double(p.gain)};
    plan.adopted = 0;
    plan.paid_epoch = epoch;
    plan.current.store(p.client, std::memory_order_relaxed);
    plan.allowance.store(p.allowance, std::memory_order_relaxed);
    shard_pulls()->begin(p, epoch);
    lb_deadline_ns_.store(rounds::add(now_ns(), p.allowance), std::memory_order_release);
    lb_ack_[p.to].store((epoch << 8) | static_cast<uint8_t>(LbStage::ClientDrain),
                        std::memory_order_relaxed);
    lb_stage_.store(LbStage::ClientDrain, std::memory_order_release);
    handoff_wake(p.from);
    return true;
}

#ifdef TOMO_TEST_CLIENT_MOVE
// A directed transport check needs a real client-LB transfer without racing the
// policy's sampled load or the destination's three-source-pass ACK budget. The
// DEBUG caller runs ON the destination: reserve its capacity before publishing
// the ordinary ClientDrain. The source still owns all readiness/transfer work.
// Contract: DEBUG CLIENT-LB executes on the destination IO. Under shape_transition_mu_, check
// observed source and destination capacity, then seq_cst-gate record reuse against
// client_readers. Initialize ACKs/epoch/deadline before release-publishing ClientDrain with the
// destination already acknowledged. Rejections return false with an error; the source performs
// readiness checks and transfer. A failed wake relies on subsequent source progress/park
// timeout.
__attribute__((cold, noinline)) bool Server::lb_debug_move_client(uint64_t id, uint32_t destination,
                                                                  std::string& error) {
    if (!client_lb_signals_enabled()) {
        error = "ERR DEBUG CLIENT-LB requires client-lb 1";
        return false;
    }
    std::lock_guard<std::mutex> transition_lock(shape_transition_mu_);
    if (destination >= nthreads() || lb_stage() != LbStage::Idle || boundary_dispatch_paused() ||
        cfgfix_control_busy(*this) || aof_.holding_replies() || snapshot_.in_progress() ||
        loading()) {
        error = "ERR DEBUG CLIENT-LB requires idle topology and an IO destination";
        return false;
    }
    uint32_t source = 0;
    if (!command_client_directory_find(id, source) || source >= nthreads() ||
        source == destination) {
        error = "ERR DEBUG CLIENT-LB requires a different live IO owner";
        return false;
    }
    LbClientMove move{id, source, destination, 0};
    if (!thread(destination).prepare_client_capacity(1)) {
        error = "ERR DEBUG CLIENT-LB destination capacity unavailable";
        return false;
    }
    // Match normal PlanReady's SC gate before reusing the immutable move record.
    // An old reader may still be retiring after cancellation published Idle.
    lb_stage_.store(LbStage::PlanReady, std::memory_order_seq_cst);
    if (lb_plan_->client_readers.load(std::memory_order_seq_cst) != 0) {
        lb_stage_.store(LbStage::Idle, std::memory_order_release);
        error = "ERR DEBUG CLIENT-LB previous move still has readers";
        return false;
    }
    for (uint32_t tid = 0; tid < nthreads(); ++tid)
        lb_ack_[tid].store(0, std::memory_order_relaxed);
    lb_coordinator_ = destination;
    lb_client_move_ = move;
    const uint64_t epoch = lb_epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
    // Match lb_ack's epoch/stage tag BEFORE ClientDrain makes the record visible.
    lb_ack_[destination].store((epoch << 8) | static_cast<uint8_t>(LbStage::ClientDrain),
                               std::memory_order_relaxed);
    lb_deadline_ns_.store(now_ns() + LbAutotune::kMoveTimeoutNs, std::memory_order_release);
    lb_stage_.store(LbStage::ClientDrain, std::memory_order_release);
    // The source performs the move and may be parked: ring it from this (destination) thread.
    if (Ring* mine = thread(destination).ring())
        thread(move.source).knock(thread(destination), *mine);
    return true;
}
#endif

// Contract: the caller holds shape_transition_mu_ and is about to take the snapshot exclusion. A
// plan or a drain has moved nothing yet and gives way to it, as it does to its own deadline. Drain
// advancement, the client claim and the whole shard commit run under the same lock. A claimed
// client move (ClientMoving) is past that point and completes by itself. Current readers keep the
// client move record: its next reuse waits for them.
void Server::lb_withdraw_for_capture() {
    const LbStage stage = lb_stage();
    if (stage == LbStage::Handoff) {
        handoff_withdraw();  // a claimed shard is like a claimed client: it completes by itself
        return;
    }
    if (stage == LbStage::Idle || stage == LbStage::ClientMoving) return;
    (stage == LbStage::ClientDrain ? lb_client_refused_ : lb_transition_refused_)
        .fetch_add(1, std::memory_order_relaxed);
    lb_publish_idle();
}

// The main thread: samples for INFO and a look after the databases, ten times a second as long as
// anybody works. When nothing has been counted for a whole window it rests, until a worker's cron rings
// (IoLoop::client_cron_pass). No LB polling.
void Server::/* TOMO_TOOL_BIND monitor_controllers */ monitor_controllers() {
    uint64_t next_info_ms = 0;
    for (;;) {
        if (shutting_down().load(std::memory_order_relaxed)) break;
        // Also covers a worker's boot failure, before it could publish normal shutdown.
        bool stopped = false;
        for (uint32_t tid = 0; tid < nthreads(); ++tid)
            stopped |= thread(tid).stop_flag().load(std::memory_order_relaxed);
        if (stopped) break;
        databases().monitor(*this);
        const uint64_t now_ms = now_ns() / 1000000;
        if (now_ms >= next_info_ms) {
            const bool quiet = info_stats_tick(*this);
            next_info_ms = now_ms + 100;
            if (quiet && !databases().monitored() && main_wait_.rest()) {
                // Whoever has counted something since then rings, or is seen here.
                const bool rests = info_stats_quiet(*this) && !databases().monitored();
                if (rests && main_wait_.wait(MainWait::kNoTime)) wake_for_clock();
                main_wait_.work();
                if (rests) info_stats_resume();
            }
        }
        if (shutting_down().load(std::memory_order_relaxed)) break;
        const uint64_t finished_ms = now_ns() / 1000000;
        uint32_t wait_ms = lb_tick_ms();
        wait_ms = std::min<uint64_t>(wait_ms,
                                     next_info_ms > finished_ms ? next_info_ms - finished_ms : 0);
        // Revisit ACK progress on a cron beat even with the shadow net stretched.
        if constexpr (!kSingleDatabase) wait_ms = std::min(wait_ms, 1000u / configured_hz());
        if (main_wait_.wait(wait_ms)) wake_for_clock();
    }
}

// The wall clock was set. A worker reads it after it has marked itself as parked, so it either is
// parked here or reads the new time.
void Server::wake_for_clock() {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    for (uint32_t tid = 0; tid < nthreads(); ++tid) interrupt_parked(tid);
}

}  // namespace tomo
