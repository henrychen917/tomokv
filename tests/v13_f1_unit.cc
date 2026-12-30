// Deterministic IO and owner turns. No socket, worker, sleep, or benchmark.
#define TOMO_STORE_REGRESSION_TEST
#include <string_view>
#include <thread>
#include <random>
#include <functional>
namespace {
void plan_site(std::string_view);
std::string_view seal_site;
unsigned seal_hits;
bool sealed(std::string_view site) {
    // A seal raised at a later gate remains closed to the next frame.
    if (!seal_site.empty() && seal_hits && site == "parser") return true;
    if (site != seal_site) return false;
    ++seal_hits;
    return true;
}
}
#define TOMO_TEST_BLOCKED(site, ...) (sealed(#site) || (__VA_ARGS__))
#define TOMO_TEST_BEFORE(site, ...) (plan_site(#site), (__VA_ARGS__))
#include "src/core/io_loop.h"

namespace {
unsigned plans, refusals;
std::function<void()> decoding_point;
tomo::Server* freeze_next_open;
void before_open() {
    if (auto* s = std::exchange(freeze_next_open, nullptr)) s->set_snapshot_atomic_barrier(true);
}
tomo::Server* change_controls;
std::string_view control_site;
uint64_t ack_version;
bool premature_ack;
void plan_site(std::string_view site) {
    if (site == "parser" && decoding_point) decoding_point();
    if (site == "scatter") ++plans;
    if (site == control_site && change_controls) {
        auto& s = *std::exchange(change_controls, nullptr);
        s.climon_tracking_added();
        ack_version = s.dispatch_version();
        for (uint32_t t = 0; t < s.nthreads(); ++t) s.tracking_config_applied(t, ack_version);
        premature_ack = s.tracking_config_ready(ack_version);
    }
}
}
// Pause just after credit, before the apply counter.
#define atomic_apply_open(tid, flag) atomic_apply_open(tid, (before_open(), flag))
#define main f1_unused_survivors_main
#include "tests/atomic_survivors_unit.cc"
#undef main
#undef atomic_apply_open

namespace tomo {
struct CoreConcurrencyTest {
    static void init(Server& s, Config& cfg) {
        cpu_set_t mask;
        CPU_ZERO(&mask);
        require(!sched_getaffinity(0, sizeof(mask), &mask), "affinity");
        std::string domain, workers;
        int n = 0;
        for (int cpu = 0; cpu < CPU_SETSIZE && n < 8; ++cpu) {
            if (!CPU_ISSET(cpu, &mask)) continue;
            if (n++) { domain += '+'; workers += ','; }
            domain += std::to_string(cpu);
            workers += "ifid@" + std::to_string(cpu);
        }
        require(n == 8 && s.topo_.declare(domain.c_str()) &&
                s.placement_.build_fused(s.topo_, workers.c_str()), "eight fused workers");
        require(s.init(cfg), "serverless fixture");
        for (uint32_t i = 0; i < s.nthreads(); ++i)
            require(s.thread(i).init_task_inbox_local_fused(task_lane_slots(s.nthreads(), s.nshards())),
                    "task inbox");
    }

    static void controls(Server& s) {
        IoLoop loop;
        loop.srv_ = &s;
        loop.self_ = &s.thread(0);
        loop.cached_now_ms_ = now_ns() / 1000000;
        std::atomic<uint8_t> limits{};
        uint32_t clock = 0;
        loop.wb_.bind(&loop.ring_, nullptr, [](void*, int32_t, const char*) { std::abort(); },
                      nullptr, [](void*, Client&, Op&) { std::abort(); }, &limits, nullptr,
                      [](void*, Client&) { return false; }, &clock, &loop.self_->sig());
        Client c(-1);
        c.set_id(41);
        auto reply_mode = [&](const char* mode) {
            Request r({"CLIENT", "REPLY", mode});
            require(loop.climon_start_client_command(&c, r.op) == IoLoop::ClimonStartResult::Sync,
                    "reply mode set");
        };
        auto ping = [&](bool skip) {
            auto& op = *c.rob().acquire();
            require(op.push_arg(Slice("PING")), "ping");
            op.spec = command_lookup(op.arg(0));
            require(!loop.climon_armed_gate(&c, op) && op.reply_skip() == skip, "skip mark");
            op.sink().append("+PONG\r\n", 7);
            c.rob().publish();
            op.state.store(OpState::Done);
        };
        s.climon_monitor_added();
        reply_mode("skip");
        s.climon_set_tracking_io(1, true);
        s.climon_tracking_added();
        s.climon_set_pause(UINT64_MAX, Server::kPauseWrite);
        s.climon_monitor_removed();
        loop.climon_refresh_armed();
        Request write({"SET", "key", "v"});
        require(loop.climon_pause_holds(c, write.op) && s.live_config_snapshot(0).tracking_armed,
                "pause and observing handlers remain armed");
        // Refuse a command twice after the one-shot hook. Reacquiring
        // the unpublished slot must restore the mark on each attempt.
        for (int retry = 0; retry < 2; ++retry) {
            auto& op = *c.rob().acquire();
            require(op.push_arg(Slice("PING")), "park PING");
            op.spec = command_lookup(op.arg(0));
            require(!op.reply_skip() && !loop.climon_armed_gate(&c, op) && op.reply_skip() &&
                    !c.rob().in_flight(), "SKIP restored while parked");
            op.clear_reply_skip();
        }
        ping(true);
        ping(false);
        bool allowed = false;
        loop.climon_prepare_suppressed(&c, allowed);
        require(allowed && c.rob().quiesced() && c.fill_buf().size() == 7 &&
                !std::memcmp(c.fill_buf().data(), "+PONG\r\n", 7), "SKIP drops exactly one PONG");
        reply_mode("off");
        ping(true);
        ping(true);
        loop.climon_prepare_suppressed(&c, allowed);
        require(allowed && c.rob().quiesced() && c.fill_buf().size() == 7, "OFF drops both PONGs");
        reply_mode("on");
        s.climon_clear_pause();
        loop.climon_refresh_armed();
        Request flush({"FLUSHALL"});
        flush.op.state.store(OpState::Done);
        loop.climon_flush_completed(c, flush.op);
        std::deque<PubSubEvent*> events;
        s.thread(1).take_pubsub_events(events);
        require(events.size() == 1 && events.front()->kind == PubSubEventKind::TrackingFlush,
                "remote FLUSHALL tracking invalidation");
        loop.pubsub_delete_event(events.front());
        s.thread(1).drain_clients([](Client*) {});
        s.climon_set_tracking_io(1, false);
        s.climon_tracking_removed();
        require(!s.climon_armed(), "all controls disarmed");
    }

#include "v13_f1_admit.inc"

    static void acl_finish(Server& s) {
        // Suspend the final finisher after its stale desired=false observation.
        s.acl_kill_broadcast_started(1);
        require(s.acl_kill_broadcasts_.fetch_sub(1) == 1 && !s.acl_active_desired_.load(),
                "last broadcast took the inactive branch");
        IoLoop admin;
        admin.srv_ = &s;
        admin.self_ = &s.thread(0);
        Client caller(-1);
        Request rule({"ACL", "SETUSER", "restricted", "on", "nopass", "~safe:*", "+get"});
        acl_command_entry(admin, caller, rule.op);
        require(rule.reply() == "+OK\r\n" && s.acl_active(), "SETUSER armed permissions");
        s.set_acl_active(false);  // resume the already-selected finisher call
        require(s.acl_active() && s.acl_active_desired_.load(), "finisher lost re-enabled ACL");
        uint32_t user;
        const auto* get = command_lookup(Slice("GET"));
        require(acl_find_user(Slice("restricted"), user) &&
                acl_check_queued(user, *get, {"GET", "outside"}) == AclDeniedReason::Key &&
                acl_check_queued(user, *get, {"GET", "safe:ok"}) == AclDeniedReason::None,
                "new policy is effective");
    }

    static void head(Server& s, const std::string& name) {
        const bool credit = name == "credit", cut = name == "cut";
        const bool write = name == "MSET" || credit;
        const bool changed = name == "change", direct = name == "direct";
        const bool alias = name == "alias", wide = name == "wide";
        const bool policy = name == "aclpark";
        Client c(-1);
        c.set_id(19);
        IoLoop loop;
        loop.srv_ = &s;
        loop.self_ = &s.thread(0);
        c.set_ifid_thread(0);
        c.set_wb_slot(loop.self_->assign_wb_slot(&c));
        if (policy) {
            Client admin(-1);
            Request create({"ACL", "SETUSER", "limited", "on", "nopass", "~*", "+mget"});
            acl_command_entry(loop, admin, create.op);
            uint32_t id;
            require(create.reply() == "+OK\r\n" && acl_find_user(Slice("limited"), id), "user");
            c.set_acl_user_idx(id);
            c.set_authenticated(true);
        }
        uint32_t last = 1;
        if (alias) {
            while (last < s.nshards() && s.worker_of_shard(last) != s.worker_of_shard(0)) ++last;
            require(last < s.nshards(), "aliased destination owner");
        }
        const auto a = key_on(s, 0, "first"), b = key_on(s, last, "last");
        std::vector<std::string> argv = write ? std::vector<std::string>{"MSET", a, "v", b, "w"}
                                              : std::vector<std::string>{"MGET", a, b};
        // Preserve the 35-key parked request after F3 replaced the 32-entry route stack.
        if (wide) for (unsigned i = 0; i < 33; ++i) argv.push_back(i % 2 ? a : b);
        if (direct) argv = {"GET", b};
        std::string wire = "*" + std::to_string(argv.size()) + "\r\n";
        for (auto& v : argv) wire += "$" + std::to_string(v.size()) + "\r\n" + v + "\r\n";
        c.commit_read(1);
        c.advance_parse(1);
        std::memcpy(c.rbuf() + c.rpos(), wire.data(), wire.size());
        c.commit_read(wire.size());
        ThreadCtx& owner = s.thread(s.worker_of_shard(last));
        const auto room = owner.task_free_slots(0);
        require(room != 0, "empty lane");
        std::vector<uint64_t> credits;
        SnapshotCut cuts[ScatterArenaPool::kStrictSnapshotWindow];
        if (credit || cut) {
            uint64_t token;
            while (s.atomic_try_admit(0, token, 1)) {
                credits.push_back(token);
                if (cut) break;
            }
            require(!credits.empty(), "armed activity");
            c.atomic_group_started();
            if (cut) for (auto& entry : cuts) {
                entry.snapshot = s.atomic_snapshot();
                require(loop.scatter_pool_.register_snapshot(s, &entry, 0), "fill cut window");
            }
        }
        else for (uint32_t i = 0; i < room; ++i)
            require(owner.post_task_quiet(0, Task{nullptr, i, 1, nullptr}, loop.self_->sig()), "fill");
        plans = refusals = 0;
        auto attempt = [&] {
            loop.capacity_wait_forget(&c);
            c.set_atomic_backpressure(false);
            loop.parse_and_dispatch<false, kGenthreadIfidBatchOps>(&c);
        };
        for (int i = 0; i < 2; ++i) {
            attempt();
            require(c.rlen() - c.rpos() + c.frame_size() == wire.size() && !c.rob().in_flight() && s.atomic_inflight() == credits.size() &&
                    !s.atomic_apply_inflight(), "refusal left an exposure or credit");
            const auto& local = loop.self_->atomic_admission_state();
            require(local.keys == credits.size() && !local.reads, "refusal holds no room");
            if (direct) {
                const auto& scratch = c.rob().at(0);
                require(!scratch.direct && !scratch.direct_cap && !scratch.direct_len,
                        "refused point request still names the output buffer");
                if (!i) c.append_fill("+push\r\n", 7);
            }
            ++refusals;
            if (!i) {
                // Compaction and a real buffer move must preserve the head, including values.
                auto* previous = c.rbuf() + c.rpos();
                c.reset_rbuf_at_quiescence();
                require(c.rbuf() != previous, "compaction witnessed");
                size_t available = 0;
                require(c.read_space(c.rcap() + 1, available, true), "grow input");
            }
        }
        if (cut || credit) {
            if (cut) {
                require(s.atomic_cut_window_refusals() && s.multi_retry_lane(0).cut_waiting,
                        "witnessed cut FIFO");
                for (auto& entry : cuts) loop.scatter_pool_.unregister_snapshot(s, &entry, 0);
            }
            for (auto token : credits) s.atomic_retire_group(0, token);
            c.atomic_group_finished();
        }
        else require(owner.drain_tasks_unmasked([](const Task&) {}) == room, "release full lane");
        if (changed) s.climon_tracking_added();
        if (name == "atomic") s.set_atomic_enabled(false);
        if (policy) {
            Client admin(-1);
            Request revoke({"ACL", "SETUSER", "limited", "resetkeys", "~safe:*"});
            acl_command_entry(loop, admin, revoke.op);
            require(revoke.reply() == "+OK\r\n", "revoke");
        }
        attempt();
        if (policy) {
            require(!c.has_input() && c.rob().in_flight() == 1 &&
                    c.rob().at(0).state.load() == OpState::Done &&
                    std::string_view(c.rob().at(0).reply.data(), c.rob().at(0).reply.size())
                        .starts_with("-NOPERM"), "parked ACL denial");
            for (uint32_t t = 0; t < s.nthreads(); ++t)
                require(!s.thread(t).drain_tasks_unmasked([](const Task&) {}), "denied task");
            require(plans == 1, "replanned blocked head before denial");
            // The fixture has no IO workers. Consume every remote permission
            // event before freeing the corresponding ACL generations.
            for (uint32_t io : s.placement().ifid_threads()) {
                if (!io) continue;
                IoLoop peer;
                peer.srv_ = &s;
                peer.self_ = &s.thread(io);
                require(peer.pubsub_drain_events() == 1, "permission event drained once");
            }
            return;
        }
        require(!c.has_input() && c.rob().in_flight() == 1, "single publication");
        Op& op = c.rob().at(0);
        if (direct) {
            require(!op.direct && c.fill_buf().size() == 7 &&
                    !std::memcmp(c.fill_buf().data(), "+push\r\n", 7),
                    "retry used a staged output region");
            require(owner.drain_tasks_unmasked([&](const Task& task) {
                require(task.client == &c && task.op_id == 0, "wrong point task");
            }) == 1, "one post after reservation");
            return;
        }
        require(op.scatter_state() && op.scatter_state()->nsub == 2, "two distinct fragments");
        const auto& local = loop.self_->atomic_admission_state();
        require(local.keys == (write ? 2 : argv.size() - 1) && local.reads == !write &&
                local.active == write, "one receipt for every key and activity only for groups");
        for (uint32_t i = 0; i < argv.size(); ++i)
            require(op.arg(i).sv() == argv[i], "exact bytes, in the block that the op pins");
        unsigned posted = 0;
        for (uint32_t t = 0; t < s.nthreads(); ++t)
            s.thread(t).drain_tasks_unmasked([&](const Task& task) {
                require(task.client == &c && task.scatter == op.scatter_state(), "same group");
                ++posted;
            });
        require(posted == (alias ? 1u : 2u), "one task for each owner exactly once");
        xshard_abandon_unpublished(op.scatter_state(), loop.scatter_pool_, 0);
        op.detach_scatter_state();
        require(!local.keys && !local.reads && !local.active, "abandon returns the whole receipt");
        std::printf("plans=%u refusals=%u published=1 tasks=%u\n", plans, refusals, posted);
        script_window_forget(s, 0, c);
        if (changed) {
            require(op.spec->flags & CmdFlags::NotifySelected, "stale handler after park");
            s.climon_tracking_removed();
        }
        require(plans == (changed || name == "atomic" ? 2u : 1u), "wrong number of plans for dispatch generations");
    }
};
} // namespace tomo
namespace {
void pause_overlap(Server& s) {
    const uint64_t end = now_ns() / 1000000 + 10000;
    s.climon_set_pause(end, Server::kPauseAll);
    s.climon_set_pause(end + 1, Server::kPauseWrite);
    require(s.climon_pause_end_ms() == end + 1 && s.climon_pause_mode() == Server::kPauseAll,
            "WRITE weakened active ALL");
    s.climon_expire_pause(end);
    require(s.climon_armed() & Server::kClimonPause, "stale expiry erased extended pause");
    s.climon_clear_pause();
    s.climon_set_pause(end, Server::kPauseWrite);
    require(s.climon_pause_mode() == Server::kPauseWrite, "UNPAUSE releases ALL");
}
void freeze(Server& s, bool flush) {
    Request r(flush ? std::vector<std::string>{"FLUSHALL"}
                    : std::vector<std::string>{"MSET", key_on(s, 0, "a"), "x", key_on(s, 1, "b"), "y"});
    ScatterArenaPool pool;
    ScatterDispatch d;
    freeze_next_open = &s;
    auto result = xshard_prepare(s, r.op, pool, 0, 1, d);
    require(!freeze_next_open && s.txn_retry_held(nullptr), "freeze interposed");
    require(result == ScatterPrepare::Backpressure && !s.atomic_apply_inflight() &&
            !s.atomic_inflight() && !d.state, "freeze missed an opening group");
    s.set_snapshot_atomic_barrier(false);
    require(xshard_prepare(s, r.op, pool, 0, 1, d) == ScatterPrepare::Ready &&
            s.atomic_apply_inflight() == 1, "reopened once");
    xshard_abandon_unpublished(d.state, pool, 0);
    require(!s.atomic_apply_inflight() && !s.atomic_inflight(), "losing open balanced");
}

#include "v13_f1_freeze.inc"

void pending_close(Server& s, std::string verb) {
    Client c(-1);
    const auto key = key_on(s, 1, "watched");
    require(multi_io(s, c, {"WATCH", key}) == "+OK\r\n" && !c.safe_to_release(), "owner WATCH");
    if (verb != "UNWATCH") {
        require(multi_io(s, c, {"MULTI"}) == "+OK\r\n", "MULTI");
        require(multi_io(s, c, {"GET", key}) == "+QUEUED\r\n", "queued child");
    }
    Request r({verb});
    MultiExecState* d = nullptr;
    require(multi_handle_io(s, c, r.op, 0, d) == MultiIoAction::Dispatch && d &&
            !d->published && !d->watched.empty(), "park after watch transfer");
    auto* cleanup = multi_prepare_close(s, c, 0);
    require(cleanup && !cleanup->watched.empty(), "unpublished WATCH list lost on disconnect");
    multi_internal_dispatch_started(cleanup);
    const auto shards = cleanup->shards;
    for (int shard : shards)
        multi_execute_task(s, multi_make_task(nullptr, UINT64_MAX, shard, cleanup), s.shard(shard),
                           s.worker_of_shard(shard), 0, nullptr);
    require(c.safe_to_release() && !s.atomic_inflight() && !multi_prepare_close(s, c, 0),
            "owner refs and admission drained once");
}

void exec_failure(Server& s, int start) {
    int failed = 0;
    const auto key = key_on(s, 1, "watch-");
    for (int budget = start; ; ++budget) {
        Client c(-1);
        require(multi_io(s, c, {"WATCH", key}) == "+OK\r\n" && !c.safe_to_release() &&
                multi_io(s, c, {"MULTI"}) == "+OK\r\n" &&
                multi_io(s, c, {"SET", key, "v"}) == "+QUEUED\r\n", "watch and queue");
        Request r({"EXEC"});
        MultiExecState* d = nullptr;
        fail_new_after = budget;
        allocation_failed = false;
        const auto outcome = multi_handle_io(s, c, r.op, 0, d);
        fail_new_after = -1;
        if (!allocation_failed) {
            require(failed > 0 && outcome == MultiIoAction::Dispatch, "OOM and success witnessed");
            std::printf("setup failures=%d\n", failed);
            return;
        }
        ++failed;
        require(outcome == MultiIoAction::Dispatch && d && !d->watched.empty() &&
                d->kind == MultiStateKind::Unwatch && d->commands.empty() &&
                d->final_reply != MultiFinalReply::Ok, "failed EXEC lost ordered WATCH cleanup");
        multi_dispatch_started(c, d);
        for (int shard : d->shards)
            require(!multi_task_retry(multi_execute_task(s, multi_make_task(&c, 0, shard, d),
                        s.shard(shard), s.worker_of_shard(shard), 0, nullptr)), "unwatch completed");
        set_state_reply(*d, r.op);
        require(r.reply().starts_with("-") && c.safe_to_release() && !s.atomic_inflight(),
                "error after cleanup");
        destroy_multi_state(d);
        if (!start) return;
    }
}
void resume(Server& s, bool pause, bool swap) {
    Client c(-1);
    Ring ring;
    ScatterArenaPool pool;
    c.set_id(84);
    const auto a = key_on(s, 0, "from-"), b = key_on(s, 1, "to-");
    Op& op = *c.rob().acquire();
    for (auto arg : {Slice("BLMOVE"), slice(a), slice(b), Slice("LEFT"), Slice("RIGHT"), Slice("0")})
        require(op.push_arg(arg), "move arg");
    op.spec = command_lookup(op.arg(0));
    BlockingDispatch d;
    require(blocking_prepare(s, c, op, 0, d) == BlockingPrepare::Ready && !d.state->deadline_ms,
            "untimed move");
    c.set_blocked(true);
    c.barrier_acquire(BarrierOwner::Blocking);
    op.attach_blocking_state(d.state);
    c.rob().publish();
    d.state->phase.store(BlockingPhase::MoveRequested);
    require(local(s, {"RPUSH", a, "only"}) == ":1\r\n", "one movable element");
    auto retry = [&] {
        return pause ? blocking_resume_move_iofused(s, s.thread(0), ring, c, pool)
                     : blocking_resume_move(s, s.thread(0), ring, c, pool);
    };
    if (pause) s.climon_set_pause(now_ns() / 1000000 + 10000, Server::kPauseAll);
    else c.barrier_acquire(BarrierOwner::Debug);
    require(!retry() && op.blocking_state() == d.state && !s.atomic_inflight(),
            "blocked resume bypassed a foreign gate");
    if (pause) s.climon_clear_pause();
    else c.barrier_release(BarrierOwner::Debug);
    s.set_snapshot_atomic_barrier(true);
    require(!retry() && op.blocking_state() == d.state, "freeze prevents a new phase");
    s.set_snapshot_atomic_barrier(false);
    auto& owner = s.thread(s.worker_of_shard(1));
    const auto room = owner.task_free_slots(0);
    for (uint32_t i = 0; i < room; ++i)
        require(owner.post_task_quiet(0, Task{nullptr, i, 1, nullptr}, s.thread(0).sig()),
                "fill move destination");
    require(room && !retry() && op.blocking_state() == d.state &&
            d.state->phase.load() == BlockingPhase::MoveRequested &&
            !s.atomic_inflight() && !s.atomic_apply_inflight(), "move retained a provisional group");
    require(owner.drain_tasks_unmasked([](const Task&) {}) == room, "free move destination");
    if (swap) {
        seal_site = "blocking_commit";
        require(!retry() && seal_hits == 1 && op.blocking_state() == d.state &&
                !s.atomic_inflight() && !s.atomic_apply_inflight() && c.scatter_barrier(),
                "sealed blocking phase retained resources");
        seal_site = {};
        control_site = "blocking";
        change_controls = &s;
        require(!retry() && !change_controls && !premature_ack &&
                op.blocking_state() == d.state && !s.atomic_inflight() &&
                !s.atomic_apply_inflight() && c.scatter_barrier(), "stale blocking resume");
        s.climon_tracking_removed();
    }
    require(retry() && op.scatter_state() && !retry() && c.scatter_barrier() &&
            c.rob().in_flight() == 1, "matching phase must start once and keep younger work gated");
    bool done = false;
    std::vector<Task> pending;
    for (unsigned turn = 0; turn < kRobWindow && !done; ++turn) {
        for (uint32_t t = 0; t < s.nthreads(); ++t)
            s.thread(t).drain_tasks_unmasked([&](const Task& task) { pending.push_back(task); });
        auto wave = std::exchange(pending, {});
        for (const auto& task : wave) {
            require(task.scatter == op.scatter_state() && c.scatter_barrier(), "phase custody");
            const auto tid = s.worker_of_shard(task.shard);
            if (xshard_execute(task, s.shard(task.shard), op, tid) != ScatterTaskResult::Complete) {
                pending.push_back(task);
                continue;
            }
            const auto result = xshard_complete(s, s.thread(tid), ring, task, op);
            if (result == ScatterFinish::CommitQueued) {
                xshard_queue_commit(s, s.thread(tid), task);
                xshard_flush_commits(s, s.thread(tid), ring, &done,
                    [](void* flag, Client*) { *static_cast<bool*>(flag) = true; });
            } else if (result == ScatterFinish::Final) done = true;
            else require(result == ScatterFinish::Waiting, "unexpected move retry");
        }
    }
    require(done && pending.empty() && c.scatter_barrier(), "finished behind Blocking barrier");
    op.state.store(OpState::Done);
    xshard_retire(s, s.thread(0), ring, c, op, pool, 0, nullptr, nullptr, nullptr);
    require(!c.blocked() && !c.scatter_barrier() &&
            local(s, {"LLEN", a}) == ":0\r\n" && local(s, {"LLEN", b}) == ":1\r\n" &&
            std::string_view(op.reply.data(), op.reply.size()) == "$4\r\nonly\r\n",
            "one move and one reply");
    release_records(s);
    pool.reap_deferred();
}

void exec_plan(Server& s, std::vector<std::string> args, std::vector<uint32_t> keys,
               bool arm = false) {
    Client c(-1);
    require(multi_io(s, c, {"MULTI"}) == "+OK\r\n", "MULTI");
    require(multi_io(s, c, args) == "+QUEUED\r\n", "queue");
    if (arm) s.climon_tracking_added();
    Request r({"EXEC"});
    MultiExecState* state = nullptr;
    require(multi_handle_io(s, c, r.op, 0, state) == MultiIoAction::Dispatch && state &&
            state->commands.size() == 1, "prepared one child");
    const auto& child = *state->commands[0];
    if (arm) require(child.op->spec->flags & CmdFlags::NotifySelected, "queued clean handler stale");
    require(child.key_args == keys, "option or non-key claimed by child");
    if (arm) s.climon_tracking_removed();
}
void claims(Server& s, bool script, bool spill) {
    const auto limit = kTxnClaimsPerShard;
    std::vector<std::string> keys;
    for (unsigned i = 0; keys.size() < limit + 1; ++i) {
        std::string k = "claim-" + std::to_string(i);
        if (!sid(s, k)) keys.push_back(k);
    }
    for (unsigned n : {limit - 1, limit, limit + 1}) {
        if (spill && n <= limit) continue;
        Client c(-1);
        MultiExecState* state = nullptr;
        ScatterArenaPool pool;
        ScatterDispatch dispatch;
        std::vector<std::string> args;
        if (script) args = {"EVAL", "return 1", std::to_string(n + 2)};
        else args = {"MGET"};
        args.insert(args.end(), keys.begin(), keys.begin() + n);
        args.push_back(keys[0]);
        args.push_back(key_on(s, 1, "other"));
        Request r(args);
        const std::vector<TxnClaim>* list;
        if (script) {
            require(xshard_prepare(s, r.op, pool, 0, c.id(), dispatch, true, &c) ==
                    ScatterPrepare::Ready, "prepare script");
            auto& group = *dispatch.state;
            if (spill) {
                // Fail each successive allocator call until reaching a full
                // prepublication build. There is no attach on any OOM path.
                int failures = 0;
                for (;;) {
                    fail_new_after = failures;
                    allocation_failed = false;
                    const bool ok = script_group_prepare(group, s, 0, r.op);
                    fail_new_after = -1;
                    if (ok) break;
                    require(allocation_failed && !group.group_attempt(), "partial spill survived");
                    ++failures;
                }
                require(failures && group.group_attempt()->claims[0].size() == n,
                        "exact script spill missing at publication");
                std::printf("script setup failures=%d\n", failures);
            } else require(script_group_prepare(group, s, 0, r.op), "prepare script claims");
            require(txn_group_arrive(group, s.shard(0), r.op), "script arrival");
            list = &group.group_attempt()->claims[0];
        } else {
            require(multi_io(s, c, {"MULTI"}) == "+OK\r\n" &&
                    multi_io(s, c, args) == "+QUEUED\r\n", "queue wide read");
            Request exec({"EXEC"});
            require(multi_handle_io(s, c, exec.op, 0, state) == MultiIoAction::Dispatch && state,
                    "EXEC plan");
            list = &state->claims[state->slot(0)];
        }
        std::printf("%s distinct=%u claims=%zu\n", script ? "script" : "EXEC", n, list->size());
        require(list->size() == n, "wide plan became a whole-shard claim");
        const auto unrelated = key_on(s, 0, "unrelated");
        for (auto& claim : *list)
            require(!claim.key.empty() && claim.key.slice().sv() != unrelated, "unrelated conflict");
        if (script) xshard_abandon_unpublished(dispatch.state, pool, 0);
    }
}
}
int main(int argc, char** argv) {
    require(argc == 2, "select one schedule");
    const std::string name = argv[1];
    require(command_registry_init(name == "route"), "command registry");
    // Only the cut FIFO fixture borrows the strict slot limit.
    if (name == "cut") ScatterArenaPool::snapshot_window = ScatterArenaPool::kStrictSnapshotWindow;
    Config cfg;
    cfg.databases = (name == "route" || name == "differ") ? 16 : 1;
    cfg.shards = 16;
    cfg.thread_mode = ThreadMode::Fused;
    cfg.key_lb = cfg.client_lb = 0;
    cfg.read_local = name == "seal_local_read";
    cfg.atomic = 1;
    cfg.save.clear();
    Server server;
    CoreConcurrencyTest::init(server, cfg);
    command_bind_server(&server);
    std::string error;
    require(acl_initialize(server, cfg, error), "ACL");
    if (name == "swap") CoreConcurrencyTest::swap_readers(server);
    else if (name == "points") CoreConcurrencyTest::point_run(server);
    else if (name == "seal_local_read") CoreConcurrencyTest::local_seal(server);
    else if (name.starts_with("seal_")) CoreConcurrencyTest::seal(server, std::string_view(name).substr(5));
    else if (name == "differ") CoreConcurrencyTest::controls_differ(server);
    else if (name == "admin") CoreConcurrencyTest::admin_selection(server);
    else if (name == "pause") pause_overlap(server);
    else if (name == "controls") {
        CoreConcurrencyTest::controls(server);
        CoreConcurrencyTest::pop_events(server);
    }
    else if (name == "acl") CoreConcurrencyTest::acl_finish(server);
    else if (name == "recover_exec" || name == "recover_mset") recover_generation(server, name == "recover_exec");
    else if (name == "exec_open" || name == "exec_retry") exec_freeze(server, name == "exec_retry");
    else if (name.starts_with("retry_")) redispatch_freeze(server, name);
    else if (name == "freeze" || name == "flush") freeze(server, name == "flush");
    else if (name == "alias" || name == "wide" || name == "aclpark" || name == "atomic" ||
             name == "direct" || name == "MGET" || name == "MSET" || name == "credit" || name == "cut" || name == "change")
        CoreConcurrencyTest::head(server, name);
    else if (name == "EXEC" || name == "DISCARD" || name == "UNWATCH") pending_close(server, name);
    else if (name == "claims" || name == "script" || name == "spill")
        claims(server, name != "claims", name == "spill");
    else if (name == "setup" || name == "first") exec_failure(server, name == "setup");
    else if (name == "barrier" || name == "paused_move" || name == "move_swap" || name == "move_swap_fused")
        resume(server, name == "paused_move" || name == "move_swap_fused", name.starts_with("move_swap"));
    else if (name == "load_script" || name == "flush_script" || name == "functions")
        CoreConcurrencyTest::registry(server, name);
    else if (name == "parser" || name == "scatter" || name == "ack")
        CoreConcurrencyTest::change_in_pass(server, name);
    else if (name == "generation" || name == "route" || name == "broadcast") {
        CoreConcurrencyTest::writer(server, name);
        if (name == "route") CoreConcurrencyTest::namespaces(server);
    }
    else if (name == "room" || name == "revoke") CoreConcurrencyTest::exec_room(server, name == "revoke");
    else if (name == "geo") exec_plan(server, {"GEORADIUS", "s", "0", "0", "1", "km", "STORE", "d"}, {1, 7});
    else if (name == "stream") exec_plan(server, {"XREADGROUP", "GROUP", "streams", "c", "STREAMS", "s", ">"}, {5});
    else if (name == "notify") exec_plan(server, {"SET", "k", "v"}, {1}, true);
    else if (name == "zunion") exec_plan(server, {"ZUNION", "2", "a", "b", "WITHSCORES"}, {2, 3});
    else if (name == "sintercard") exec_plan(server, {"SINTERCARD", "2", "a", "b", "LIMIT", "2"}, {2, 3});
    else if (name == "store") exec_plan(server, {"ZUNIONSTORE", "d", "2", "a", "b", "WEIGHTS", "1", "2"}, {1, 3, 4});
    else require(false, "unknown schedule");
    acl_shutdown();
    std::printf("PASS %s\n", argv[1]);
}
