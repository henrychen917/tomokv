// Serverless X0 schedules. Each invocation starts with an empty sample history.
// No sleeping or timer-based rescue.
#include "tests/fixed_window.h"
#include "src/core/io_loop.h"
#include "src/cmd/xshard.cc"

namespace tomo {
static void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL X0 %s\n", what);
        std::exit(1);
    }
}


struct CoreConcurrencyTest {
    static constexpr unsigned workers = 8, depth = 8;
    Server s;
    IoLoop io;
    std::unique_ptr<FusedExLoop[]> owners{new FusedExLoop[workers]};
    PassRequests pass;
    unsigned window, peer = 0, sid = 0;
    bool reorder;
    wblat::Thread* wb;

    explicit CoreConcurrencyTest(bool r7, bool local, bool epoll) : reorder(r7) {
        cpu_set_t allowed;
        check(!sched_getaffinity(0, sizeof(allowed), &allowed), "affinity");
        std::string domain, placement;
        unsigned n = 0;
        for (int cpu = 0; cpu < CPU_SETSIZE && n < workers; ++cpu) {
            if (!CPU_ISSET(cpu, &allowed)) continue;
            if (n++) { domain += '+'; placement += ','; }
            domain += std::to_string(cpu);
            placement += "ifid@" + std::to_string(cpu);
        }
        check(n == workers && s.topo_.declare(domain.c_str()) &&
              s.placement_.build_fused(s.topo_, placement.c_str()), "fused CPUs");
        Config cfg;
        cfg.thread_mode = ThreadMode::Fused;
        cfg.databases = kSingleDatabase ? 1 : 16;
        cfg.shards = 16;
        cfg.atomic = 1;
        cfg.strict_order = kStrictBuild;
        cfg.read_local = local;
        cfg.reorder = r7;
        cfg.key_lb = cfg.client_lb = 0;
        if (epoll) cfg.net_io = NetIoEngine::Epoll;
        cfg.save.clear();
        check(s.init(cfg) && s.nthreads() == workers && s.nshards() == cfg.shards, "geometry");
        command_bind_server(&s);
        window = 256;
        fixed_window(s, window);
        check(!s.atomic_inflight(), "empty atomic window");
        for (unsigned i = 0; i < workers; ++i) {
            auto& t = s.thread(i);
            check(t.init_task_inbox_local_fused(task_lane_slots(workers, cfg.shards)) &&
                  owners[i].init(&s, &t), "owner inbox and ring");
            owners[i].activate_fused();
            owners[i].bind_fused_completion(nullptr, [](void*, Client*) {});
            owners[i].refresh_live_config();
            if (local) t.publish_read_local_quiescent(s.read_local_epoch());
            t.set_ring(&owners[i].ring());
        }
        io.srv_ = &s;
        io.self_ = &s.thread(0);
        io.fused_executor_ = &owners[0];
        if (local) io.self_->set_read_local_lane_active(true);
        io.refresh_notify_config();
        wb = s.wb_group_thread(0);
        check(wb != nullptr, "B3 enabled");
        pass_requests_local = &pass;
        pass.allowance = task_pass_allowance(workers);
        while (sid < s.nshards() && !s.worker_of_shard(sid)) ++sid;
        check(sid < s.nshards(), "remote owner");
    }
    ~CoreConcurrencyTest() {
        const auto& local = s.thread(0).atomic_admission_state();
        check(!peer && !s.atomic_inflight() && !local.keys && !local.reads && !local.queued &&
              s.window_climb().limit == window && io.capacity_waiters_.empty(), "zero residual debt");
        pass_requests_local = nullptr;
        if (s.read_local_enabled()) {
            io.self_->set_read_local_lane_active(false);
            for (unsigned i = 0; i < workers; ++i) {
                s.thread(i).publish_read_local_parked(s.read_local_epoch());
                owners[i].read_local_shutdown_drain();
            }
            for (unsigned i = 0; i < s.nshards(); ++i)
                s.shard(i).store().configure_read_local(false, {});
        }
        for (unsigned i = 0; i < s.nshards(); ++i)
            s.shard(i).store().atomic_shutdown_release_records();
        io.scatter_pool_.reap_deferred(UINT32_MAX);
        command_bind_server(nullptr);
    }

    std::string key(unsigned shard, unsigned id) {
        for (unsigned i = 0; i < kNumBuckets; ++i) {
            auto name = "x" + std::to_string(id) + "-" + std::to_string(i);
            if (unsigned(s.router().shard_of(FlatStore::hash_key(Slice(name)))) == shard) return name;
        }
        std::abort();
    }
    void attach(Client& c, unsigned id) {
        c.set_id(id);
        c.set_ifid_thread(0);
        c.set_wb_slot(io.self_->assign_wb_slot(&c));
        // Record disjoint writes from the first frame. An unrecorded older group fences every key.
        if (!kStrictBuild) {
            if (s.read_local_enabled()) c.rob().start_write_record();
            else check(c.rob().start_open_writes(s.atomic_commit_drawn()), "track open writes");
        }
    }
    void append(Client& c, unsigned count, bool write = true) {
        std::string wire;
        for (unsigned j = 0; j < count; ++j) {
            wire += write ? "*17\r\n$4\r\nMSET\r\n" : "*9\r\n$4\r\nMGET\r\n";
            for (unsigned k = 0; k < 8; ++k) {
                // A later receive needs fresh keys too, or it waits for its own first write before
                // it can join the line for room.
                auto name = key((sid + k + (write ? 0 : 8)) % s.nshards(),
                                c.id() * 100 + (c.rob().dispatch_id() + j) * 8 + k);
                wire += "$" + std::to_string(name.size()) + "\r\n" + name + "\r\n";
                if (write) wire += "$1\r\nx\r\n";
            }
        }
        size_t n;
        check(c.read_space(wire.size(), n, true) && n >= wire.size(), "complete receive");
        std::memcpy(c.rbuf() + c.rlen(), wire.data(), wire.size());
        c.commit_read(wire.size());
    }
    void parse(Client& c) {
        if (reorder) io.r7_parse_entry<false, kGenthreadIfidBatchOps>(&c);
        else io.parse_entry<false, kGenthreadIfidBatchOps>(&c);
    }
    void fresh(Client& c) {
        PassRequestWindow visit;
        if (c.atomic_backpressure()) script_window_resume(s, io.scatter_pool_, 0, c);
        if (!c.parse_backpressure()) parse(c);
    }
    unsigned retry(bool spent = false) {
        PassRequestWindow visit;
        io.self_->take_task_room();
        if (spent) pass.used = pass.allowance;
        return io.capacity_wait_retry([&](Client* c) { parse(*c); });
    }
    void retire(Client& c, bool oom = false) {
        auto& rob = c.rob();
        for (unsigned turn = 0; turn < kRobWindow && !rob.quiesced(); ++turn) {
            for (unsigned i = 0; i < workers; ++i) {
#if TOMO_STRICT_BUILD
                s.ord_poll(i);
#endif
                auto& owner = owners[i];
                owner.service_multi_retries();
                owner.service_atomic_deferred();
                owner.service_xshard_retries();
                owner.service_ordered_deferred();
                if (reorder) {
                    owner.r7_drain_tasks<>(true);
                    owner.held_admit_all<false>(r7::BarrierAdmissions);
                } else owner.drain_tasks(true);
                owner.flush_xshard_commits();
            }
#if TOMO_STRICT_BUILD
            const auto saved = rob_drain_cut;
            rob_drain_cut = {&rob, io.strict_retire_limit(c)};
#endif
            rob.drain([&](Op& op) {
                check(op.has_scatter_state() && op.wb_group_valid, "published grouped scatter");
                xshard_retire(s, *io.self_, io.ring_, c, op, io.scatter_pool_, 0, nullptr, nullptr, nullptr);
                op_materialise_code(op);
                std::string reply;
                if (op.direct_len) reply.append(op.direct, op.direct_len);
                reply.append(op.reply.data(), op.reply.size());
                check(reply == (oom ? "-OOM command not allowed when used memory > 'maxmemory'.\r\n" :
                    op.cmd_name().eq_icase("blmove") ? "$4\r\nonce\r\n" :
                    op.cmd_name().eq_icase("mset") ? "+OK\r\n" :
                    "*8\r\n$-1\r\n$-1\r\n$-1\r\n$-1\r\n$-1\r\n$-1\r\n$-1\r\n$-1\r\n"), "exact reply");
            });
#if TOMO_STRICT_BUILD
            rob_drain_cut = saved;
            order::wake_retired(s.strict_iop(), c, 0);
#endif
        }
        check(rob.quiesced() && !c.has_atomic_group_io(), "bounded retirement");
        io.scatter_pool_.refresh_snapshot_floor(s, 0);
    }
    void finish(Client& c, unsigned expected) {
        retire(c);
        for (unsigned i = 0; i < expected && c.has_input(); ++i) {
            retry();
            fresh(c);
            retire(c);
        }
        check(!c.has_input() && !c.capacity_wait() && c.rob().flush_id() == expected,
              "every request retired exactly once");
        io.active_.erase(&c);
        io.self_->release_wb_slot(c.wb_slot());
    }
    void fill() {
        uint64_t token;
        while (s.atomic_try_admit(0, token, 1)) ++peer;
        check(peer == window, "filled normal credits");
    }
    void release(unsigned count) {
        check(count <= peer, "peer credits");
        peer -= count;
        while (count--) {
            s.atomic_retire_group(0, 1);
        }
    }
    void grouping(bool barrier) {
        Client c(-1);
        attach(c, 1);
        if (barrier) s.set_snapshot_atomic_barrier(true);
        else fill();
        append(c, depth);
        fresh(c);
        if (barrier) {
            check(c.has_frame() && !c.rob().dispatch_id() && c.capacity_wait() && !s.atomic_inflight(), "snapshot fence");
            s.set_snapshot_atomic_barrier(false);
        } else {
            check(!c.rob().dispatch_id() && c.has_frame() && c.capacity_wait(), "no room");
            check(!retry() && !pass.wait_visits, "no retry while full");
            release(peer);
        }
        retry();
        if (!kStrictBuild) {
            check(c.rob().dispatch_id() == depth && !c.capacity_wait(), "whole captured MSET prefix");
            for (unsigned i = 0; i < depth; ++i)
                check(wblat::group_end(c.rob().at(i), i) == depth, "one B3 group across refusal");
            check(wb->counters[wblat::Groups] == 1 && wb->counters[wblat::Requests] == depth,
                  "one group and eight requests");
        }
        finish(c, depth);
    }

#if !TOMO_STRICT_BUILD
    void mixed() {
        // A peer fills its own window while this IO is cold.
        Client c(-1);
        attach(c, 2);
        append(c, 2);
        append(c, 18, false);
        check(!s.atomic_snapshot_completions(0) && !s.atomic_groups(), "fresh IO");
        uint64_t token;
        check(s.atomic_try_admit(1, token, window), "peer fills its window");
        fresh(c);
        s.atomic_retire_group(1, token);
        std::printf("cold mixed prefix=%llu\n", (unsigned long long)c.rob().dispatch_id());
        const auto& local = io.self_->atomic_admission_state();
        check(local.keys == 20 * 8 && local.active == 2 && local.reads == 18 &&
              s.atomic_groups() == 3, "twenty receipts, two local groups");
        check(c.rob().dispatch_id() == 20 && !c.atomic_backpressure() &&
              !s.atomic_cut_window_refusals(), "one visit, independent of the strict slot count");
        release(peer);
        finish(c, 20);
    }

    // One barred group, two reads already in line and one new arrival. Vary what
    // provides room, including a deadline with no owner progress whatsoever.
    void readers(bool census, bool atomic, unsigned how) {
        std::printf("readers census=%d atomic=%d how=%u\n", census, atomic, how);
        Client group(-1), first(-1), gone(-1), next(-1), fresh_read(-1);
        unsigned id = 10;
        for (Client* c : {&group, &first, &gone, &next, &fresh_read}) attach(*c, ++id);
        fill();
        s.set_atomic_enabled(atomic);
        if (!atomic) s.script_intent_owners_.store(1);  // forces the MSET
        auto& local = io.self_->atomic_admission_state();
        append(group, 1);
        fresh(group);
        append(first, 2, false);
        fresh(first);
        append(gone, 1, false);
        fresh(gone);
        check(local.queued.groups == 1 && local.queued.reads == 2 && !local.reads &&
              !io.capacity_credit_ready(), "three refusals, none can use room");
        if (census) check(s.census_barrier_raise(), "FLUSH barrier");
        else s.set_snapshot_atomic_barrier(true);
        io.capacity_wait_forget(&gone);
        io.active_.erase(&gone);
        io.self_->release_wb_slot(gone.wb_slot());
        check(local.queued.reads == 1 && !gone.capacity_wait() && !retry(), "close unlinked one read");
        if (how == 0) release(1);
        if (how == 1) s.window_climb().limit = window + 1;
        if (how == 2) io.self_->window_patience().took_ns = 0;
        check(io.capacity_credit_ready() == (how != 2) && s.window_waits_for_room(0),
              "read checks room while groups wait at a barrier");
        if (how == 1)
            check(!retry(true) && io.capacity_carried_ && first.capacity_wait() &&
                  !first.rob().dispatch_id() && io.capacity_credit_ready(),
                  "a spent pass carries the first read's turn across a limit rise");
        append(next, 1, false);
        fresh(next);
        check(next.capacity_wait() && local.queued.reads == 2, "no leapfrog on fresh arrival");
        check(retry() && first.rob().dispatch_id() == 2 && !group.rob().dispatch_id() &&
              next.capacity_wait() && local.reads == 2 && local.active == peer &&
              local.keys == peer + 16 && !s.atomic_apply_inflight(), "oldest eligible visit goes whole");
        io.self_->window_patience().took_ns = UINT64_MAX / 4;
        s.window_climb().limit = window;
        release(peer);
        finish(first, 2);
        check(io.capacity_credit_ready() && retry() && next.rob().dispatch_id() == 1 &&
              !local.queued.reads && group.capacity_wait(), "older read still goes first");
        finish(next, 1);
        check(!io.capacity_credit_ready() && !s.window_waits_for_room(0), "only a barred group remains");
        const auto activity = s.atomic_mode_state();  // stores can still hold old versions
        append(fresh_read, 1, false);
        fresh(fresh_read);
        check(fresh_read.rob().dispatch_id() == 1 && !fresh_read.capacity_wait(),
              "fresh read passes the barred group");
        check(local.reads == 1 && !s.atomic_inflight() && s.atomic_mode_state() == activity,
              "only a read is active");
        finish(fresh_read, 1);
        if (census) s.census_barrier_lower();
        else s.set_snapshot_atomic_barrier(false);
        check(io.capacity_credit_ready() && retry() && !group.capacity_wait() && local.active == 1 &&
              !local.queued, "barrier over, group resumes");
        finish(group, 1);
        s.script_intent_owners_.store(0);
        s.set_atomic_enabled(true);
    }

    unsigned wakes() {
        auto& ring = *io.self_->ring();
        ring.submit_and_reap();
        unsigned n = 0;
        ring.for_each_cqe([&](io_uring_cqe* e) { n += ur_kind(e->user_data) == UrKind::Wake; });
        return n;
    }
    void ceiling() {
        Client c(-1);
        attach(c, 4);
        fill();
        append(c, 1);
        fresh(c);
        uint64_t token;
        // Without room the frame is not visited, and it keeps its place.
        check(c.has_frame() && !c.rob().dispatch_id() && c.capacity_wait() && !retry() && !pass.wait_visits &&
              !io.capacity_credit_ready() && io.self_->atomic_admission_state().queued, "hard cap and credit arm");
        release(1);
        check(!retry(true) && pass.skipped && c.has_frame() && !c.rob().dispatch_id(),
              "exhausted pass carries turn");
        check(!s.atomic_try_admit(0, token, 1), "younger issuer cannot take protected credit");
        check(retry() && c.rob().dispatch_id() == 1 && io.self_->atomic_admission_state().keys == peer + 8,
              "its turn comes next");
        release(peer);
        finish(c, 1);
    }
    void crowd(unsigned count, unsigned grants) {
        // Isolate local window order from B1 cohort rotation (covered by ceiling).
        pass.allowance = std::max(pass.allowance, count * 8);
        // Every head starts at the full share. Its second frame joins the tail
        // while the first still holds the grant. This keeps younger
        // contenders arriving throughout the first FIFO sweep.
        fill();
        check(peer == window && count % grants == 0, "crowd at the share boundary");
        std::vector<std::unique_ptr<Client>> queue;
        for (unsigned i = 0; i < count; ++i) {
            auto& c = *queue.emplace_back(std::make_unique<Client>(-1));
            attach(c, i + 1);
            append(c, 1);
            fresh(c);
            check(c.has_frame() && c.capacity_wait() && !c.rob().dispatch_id(), "unpublished head");
        }
        check(!retry() && !pass.wait_visits && io.capacity_waiters_.size() == count &&
              !s.atomic_apply_inflight(), "no attempts or effects at the full share");
        release(grants * 8);
        for (unsigned frame = 1; frame <= 2; ++frame) {
            for (unsigned i = 0; i < count; i += grants) {
                unsigned taken = 0;
                for (unsigned n = 0; n < count && !taken; ++n) taken = retry();
                check(taken == grants &&
                      io.self_->atomic_admission_state().keys == window, "exactly the released grants");
                for (unsigned j = i; j < i + grants; ++j) {
                    auto& c = *queue[j];
                    check(c.rob().dispatch_id() == frame && c.has_atomic_group_io(),
                          "oldest eligible head first");
                    check(!c.capacity_wait(), "served head leaves the line");
                    if (frame == 1) {
                        append(c, 1);
                        fresh(c);
                        check(c.has_frame() && c.capacity_wait() && c.atomic_backpressure() &&
                              c.rob().dispatch_id() == 1, "younger suffix joins behind its peers");
                    }
                }
                for (unsigned j = i; j < i + grants; ++j) {
                    if (frame == 1) retire(*queue[j]);
                    else finish(*queue[j], 2);
                }
                check(s.atomic_inflight() == peer && !s.atomic_apply_inflight(),
                      "every grant returned once");
            }
        }
        check(s.atomic_groups() == window + 2 * count, "one admission per crowd frame");
        release(peer);
        std::printf("crowd=%u grants=%u replies=%u share=%u\n", count, grants, 2 * count, window);
    }

    void move() {
        // F8. The blocked phase already owns its ROB slot. A remote
        // credit return must ring this issuer even with no parser bytes.
        Client c(-1);
        attach(c, 7);
        const auto a = key(sid, 1), b = key((sid + 1) % s.nshards(), 2);
        auto& op = *c.rob().acquire();
        wblat::prepare(op);
        for (auto arg : {Slice("BLMOVE"), Slice(a), Slice(b), Slice("LEFT"), Slice("RIGHT"), Slice("0")})
            check(op.push_arg(arg), "BLMOVE argument");
        op.spec = command_lookup(op.arg(0));
        BlockingDispatch dispatch;
        check(blocking_prepare(s, c, op, 0, dispatch) == BlockingPrepare::Ready, "F8 registration");
        op.attach_blocking_state(dispatch.state);
        c.set_blocked(true);
        c.barrier_acquire(BarrierOwner::Blocking);
        c.rob().publish();
        wblat::form(c, 0);
        dispatch.state->phase.store(BlockingPhase::MoveRequested);
        Op push;
        push.reset();
        for (auto arg : {Slice("RPUSH"), Slice(a), Slice("once")})
            check(push.push_arg(arg), "RPUSH argument");
        push.spec = command_lookup(push.arg(0));
        push.shard = sid;
        push.hash = FlatStore::hash_key(push.arg(1));
        push.spec->handler(s.shard(sid), push);
        check(std::string_view(push.reply.data(), push.reply.size()) == ":1\r\n", "one source value");
        fill();
        check(peer == window && !io.capacity_resume_move(&c) && c.capacity_wait() &&
              !op.has_scatter_state() && !c.has_input(), "F8 refused at hard cap");
        io.self_->arm_blocked();
        check(!io.capacity_credit_ready() && !wakes(), "F8 last waiter armed");
        release(1);
        check(io.capacity_credit_ready(), "local release visible before parking");
        io.self_->clear_blocked();
        check(retry() && op.has_scatter_state() && !c.capacity_wait() && c.has_atomic_group_io() &&
              io.self_->atomic_admission_state().keys == peer + 2, "F8 two-key receipt");
        release(peer);
        finish(c, 1);
        check(!c.blocked() && !c.scatter_barrier(), "F8 barrier released");
    }
#endif
};
} // namespace tomo

int main(int argc, char** argv) {
    using namespace tomo;
    check(argc == 3 || argc == 4, "schedule plain|r7 [uring]");
    const std::string_view test(argv[1]), parser(argv[2]);
    g_ring_epoll_mode = argc == 3;
    const bool local = test == "m47";
    check(command_registry_init(false, true, local), "registry");
    auto fixture = std::make_unique<CoreConcurrencyTest>(parser == "r7", local, g_ring_epoll_mode);
    wblat::Binding binding(fixture->wb);
    if (local || test == "barrier") fixture->grouping(test == "barrier");
#if !TOMO_STRICT_BUILD
    else if (test == "mixed") fixture->mixed();
    else if (test == "readers") {
        for (bool census : {false, true})
            for (bool atomic : {false, true})
                for (unsigned how : {0u, 1u, 2u}) fixture->readers(census, atomic, how);
    }
    else if (test == "crowd2") fixture->crowd(2, 1);
    else if (test == "crowd342") fixture->crowd(342, 1);
    else if (test == "crowd512") fixture->crowd(512, 2);
    else if (test == "move") fixture->move();
    else if (test == "ceiling") fixture->ceiling();
#endif
    else check(false, "unknown schedule");
    std::printf("PASS X0 %s %s strict=%d db0=%d\n", argv[1], argv[2], kStrictBuild, kSingleDatabase);
}
