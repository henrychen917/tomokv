// Server members: moving a connection from one worker to another, from the census of clients to the
// deadline of the drain. tests/v13_transfer_deadline.cc compiles this file by itself.
    static constexpr size_t shard_route_slots() { return std::extent_v<decltype(shard_owner_)>; }

    // Quiesced actuator of the directed drain tests.
    bool lb_commit_shard_plan(uint64_t) {
        std::lock_guard<std::mutex> transition_lock(shape_transition_mu_);
        if (lb_stage() != LbStage::ExDrain || !lb_all_ex_acked()) return false;
        uint32_t incoming[kMaxThreads] = {};
        for (const LbShardMove& move : lb_shard_moves_) incoming[move.destination]++;
        for (uint32_t tid = 0; tid < nthreads(); tid++) {
            if (!incoming[tid]) continue;
            const auto& owned = thread(tid).shards();
            if (incoming[tid] > owned.capacity() - owned.size()) {
                lb_capacity_refused_.fetch_add(1, std::memory_order_relaxed);
                if (pull::local)
                    pull::local->refusal(lb_deadline_ns(), lb_move_timeout_ns(false), now_ns());
                lb_publish_idle();
                return false;
            }
        }
        for (const LbShardMove& move : lb_shard_moves_) {
            if (!transfer_shard_quiesced(static_cast<int32_t>(move.sid), move.source,
                                         move.destination))
                std::abort();
            lb_bucket_moves_.fetch_add(1, std::memory_order_relaxed);
            if (placement_.domain_of_thread(move.source) !=
                placement_.domain_of_thread(move.destination))
                lb_bucket_cross_domain_moves_.fetch_add(1, std::memory_order_relaxed);
        }
        lb_note_transfer(static_cast<uint32_t>(lb_shard_moves_.size()));
        lb_publish_idle();
        return true;
    }

    void lb_note_transfer(uint32_t count) {
        const uint64_t deadline = lb_deadline_ns();
        if (!deadline) return;
        const uint64_t started = deadline - lb_move_timeout_ns(lb_stage() == LbStage::ClientMoving);
        const uint64_t finished = now_ns();
        if (finished >= started && pull::local) pull::local->transfer(finished - started, count);
    }
    // Serialize the first publication of a census against the single irreversible
    // transfer edge. No lock is held over a walk, a remote answer or an IO wait.
    void client_scan_begin(size_t owners) {
        if (!lb_plan_) return;
        std::lock_guard lock(lb_plan_->census_mu);
        lb_plan_->scans += owners;
    }
    void client_scan_end() {
        if (!lb_plan_) return;
        std::lock_guard lock(lb_plan_->census_mu);
        if (!lb_plan_->scans) std::abort();
        --lb_plan_->scans;
    }
    std::unique_lock<std::mutex> client_detach_guard() {
        std::unique_lock lock(lb_plan_->census_mu);
        if (lb_plan_->scans) lock.unlock();
        return lock;
    }

    uint64_t client_move_deadline(uint64_t id) const {
        return lb_client_inflight_id_.load(std::memory_order_acquire) == id ? lb_deadline_ns() : 0;
    }
    bool lb_client_move_started(uint64_t id) {
        std::lock_guard<std::mutex> transition_lock(shape_transition_mu_);
        if (lb_client_move().id != id || lb_timed_out()) return false;
        LbStage expected = LbStage::ClientDrain;
        if (!lb_stage_.compare_exchange_strong(expected, LbStage::ClientMoving,
                                               std::memory_order_acq_rel))
            return false;
        // Empty ROB and completed subscriber/peer fences are one finite
        // milestone. Another full allowance covers the kernel drain.
        if (lb_plan_->paid_epoch)
            lb_deadline_ns_.store(rounds::add(now_ns(),lb_move_timeout_ns(true)),
                                  std::memory_order_release);
        lb_client_inflight_id_.store(id, std::memory_order_release);
        return true;
    }
    void lb_refuse_client_request() {
        std::lock_guard<std::mutex> transition_lock(shape_transition_mu_);
        if (lb_stage() != LbStage::ClientDrain) return;
        lb_client_refused_.fetch_add(1, std::memory_order_relaxed);
        if (pull::local) pull::local->refusal(lb_deadline_ns(), lb_move_timeout_ns(true), now_ns());
        lb_publish_idle();
    }
    // Every end of a transition. Idle admits the next plan, which arms its own deadline, so the
    // old one is cleared first.
    void lb_publish_idle(bool moved = false) {
        if (lb_plan_ && lb_plan_->paid_epoch) {
            // Finish the single offer only after actual installation or
            // refusal. Include elapsed control and refusal wait, even if
            // an earlier member of the same prefix already moved.
            shard_pulls()->finish(lb_plan_->paid_epoch,moved,now_ns());
            lb_plan_->paid_epoch = 0;
            lb_plan_->current.store(0,std::memory_order_release);
            lb_plan_->allowance.store(LbAutotune::kMoveTimeoutNs,std::memory_order_relaxed);
        }
        lb_deadline_ns_.store(0, std::memory_order_release);
        lb_stage_.store(LbStage::Idle, std::memory_order_release);
    }
    void lb_client_move_committed(uint64_t id, uint32_t source, uint32_t destination) {
        uint64_t expected = id;
        if (!lb_client_inflight_id_.compare_exchange_strong(expected, 0, std::memory_order_acq_rel))
            return;
        lb_client_moves_.fetch_add(1, std::memory_order_relaxed);
        if (source != destination &&
            placement_.domain_of_thread(source) != placement_.domain_of_thread(destination))
            lb_client_cross_domain_moves_.fetch_add(1, std::memory_order_relaxed);
        invalidate_load_watch(source, destination);
        lb_note_transfer(1);
        if (lb_plan_ && lb_plan_->paid_epoch && ++lb_plan_->adopted < lb_plan_->bundle.size()) {
            // The immutable endpoints and the whole destination reservation
            // survive. Select the next identity only after install ACK.
            lb_plan_->current.store(lb_plan_->bundle[lb_plan_->adopted],std::memory_order_release);
            lb_deadline_ns_.store(rounds::add(now_ns(),lb_move_timeout_ns(true)),
                                  std::memory_order_release);
            lb_stage_.store(LbStage::ClientDrain,std::memory_order_release);
            handoff_wake(source);
            return;
        }
        lb_publish_idle(true);
    }
    void lb_client_move_cancelled(uint64_t id) {
        uint64_t expected = id;
        if (lb_client_inflight_id_.compare_exchange_strong(expected, 0,
                                                           std::memory_order_acq_rel)) {
            lb_client_refused_.fetch_add(1, std::memory_order_relaxed);
            if (pull::local) pull::local->refusal(lb_deadline_ns(), lb_move_timeout_ns(true), now_ns());
            lb_publish_idle();
        }
    }
    bool lb_timed_out() const {
        const uint64_t deadline = lb_deadline_ns();
        return deadline && now_ns() >= deadline;
    }
