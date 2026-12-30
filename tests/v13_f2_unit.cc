// Deterministic turns on real queues. No worker threads, sockets or clock sleeps.
#define TOMO_STORE_REGRESSION_TEST
#include "tests/fixed_window.h"
#include "src/core/io_loop.h"
#define main f2_unused_survivors_main
#include "tests/atomic_survivors_unit.cc"
#undef main
#include "tests/open_unit.h"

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
            require(s.thread(i).init_task_inbox_local_fused(
#ifndef F2_BASE
                task_lane_slots(s.nthreads(), s.nshards())
#endif
                ), "task inbox");
    }
    static uint32_t fill(ThreadCtx& dst, ThreadCtx& src, uint32_t keep = 0) {
        const uint32_t count = dst.task_free_slots(src.id());
        require(count > keep, "nonempty fill");
        for (unsigned i = keep; i < count; ++i)
            require(dst.post_task_quiet(src.id(), Task{nullptr, i, 0, nullptr}, src.sig()), "fill");
        require(dst.task_free_slots(src.id()) == keep, "physical room");
        return count - keep;
    }
    static void pop(ThreadCtx& dst) {
        require(dst.drain_tasks_unmasked_capped<false, 1>([](const Task& t) {
            require(!t.client, "one filler"); }) == 1, "single drain");
    }
    static void append(Client& c, const std::vector<std::string>& args) {
        std::string wire = "*" + std::to_string(args.size()) + "\r\n";
        for (auto& v : args) wire += "$" + std::to_string(v.size()) + "\r\n" + v + "\r\n";
        size_t n = 0;
        require(c.read_space(wire.size(), n, true) && n >= wire.size(), "frame room");
        std::memcpy(c.rbuf() + c.rlen(), wire.data(), wire.size());
        c.commit_read(wire.size());
    }
    static void parse(IoLoop& loop, Client& c) {
        loop.parse_and_dispatch<false, kGenthreadIfidBatchOps>(&c);
    }
    static unsigned retry(IoLoop& loop, unsigned& attempts) {
        return loop.capacity_wait_retry([&](Client* c) { ++attempts; parse(loop, *c); });
    }
    static void client(IoLoop& loop, Client& c, unsigned id) {
        c.set_id(id);
        c.set_ifid_thread(loop.self_->id());
        c.set_wb_slot(loop.self_->assign_wb_slot(&c));
    }
    static void line(Server& s, const std::string& test) {
        IoLoop loop;
        loop.srv_ = &s;
        loop.self_ = &s.thread(0);
        Client a(-1), b(-1);
        client(loop, a, 1);
        client(loop, b, 2);
        auto& dst = s.thread(s.worker_of_shard(0));
        uint32_t alias = 1, other = 1;
        while (alias < s.nshards() && s.worker_of_shard(alias) != dst.id()) ++alias;
        while (other < s.nshards() && s.worker_of_shard(other) == dst.id()) ++other;
        require(alias < s.nshards() && other < s.nshards(), "two lanes and colocated shards");
        const auto k = key_on(s, 0, "a"), l = key_on(s, alias, "l"), m = key_on(s, other, "m");
        if (test == "exec" || test == "exec_age") {
            append(a, {"MULTI"});
            append(a, {"SET", k, "v"});
            parse(loop, a);
            require(a.rob().dispatch_id() == 2 && a.multi_session() &&
                    a.multi_session()->queue.size() == 1, "queued EXEC");
            fill(dst, *loop.self_);
            append(a, {"EXEC"});
            parse(loop, a);
            require(a.capacity_wait() && a.rob().dispatch_id() == 2, "EXEC really withheld");
            require(!s.atomic_inflight() && !s.atomic_apply_inflight(), "unpublished EXEC kept a credit");
            s.set_snapshot_atomic_barrier(true);
            pop(dst);
            unsigned tries = 0;
            require(!retry(loop, tries) && a.rob().dispatch_id() == 2, "snapshot holds EXEC");
            s.set_snapshot_atomic_barrier(false);
            require(retry(loop, tries) && a.rob().dispatch_id() == 3, "EXEC resumed once");
            require(s.atomic_inflight() == 1 && s.atomic_apply_inflight() == 1 &&
                    loop.self_->atomic_admission_state().keys == 1, "EXEC takes one queued command");
#ifndef F2_BASE
            if (test == "exec_age") exec_age(s, loop, dst, a, k);
            unsigned seen = 0;
            dst.drain_tasks_unmasked([&](const Task& task) {
                if (!task.client) return;
                require(task.client == &a && task.op_id == 2 && ++seen == 1, "one EXEC owner");
                auto result = MultiTaskResult::Retry;
                for (unsigned i = 0; i < kRobWindow && multi_task_retry(result); ++i)
                    result = multi_execute_task(s, task, s.shard(task.shard), dst.id(), 0, nullptr);
                require(result == MultiTaskResult::Final, "EXEC completed");
                a.rob().at(2).state.store(OpState::Done);
            });
            require(seen == 1 && a.rob().drain([&](Op& op) {
                if (op.has_multi_state()) multi_retire_entry(loop, a, op);
            }) == 3 && !s.atomic_inflight() && !s.atomic_apply_inflight() &&
                    !loop.self_->atomic_admission_state().keys, "EXEC retired once");
            require(!s.txn_key_refused(FlatStore::hash_key(Slice(k.data(), k.size()))),
                    "retired EXEC left a refusal");
            release_records(s);
            multi_owner_reap_entry(loop);
            require(loop.multi_deferred_.empty(), "EXEC record lifetime closed");
#endif
            return;
        }
        const auto filled = fill(dst, *loop.self_);
        if (test == "surplus") append(a, {"MGET", k, m});
        else append(a, {"MGET", k, l});
        parse(loop, a);
        require(a.capacity_wait() && !a.rob().in_flight() && !s.atomic_inflight(), "first refusal");
        unsigned tries = 0;
        if (test == "unchanged") {
            require(!retry(loop, tries) && !tries, "unchanged lane reparsed");
        } else if (test == "gate") {
#ifdef F2_BASE
            append(a, {"GET", m});
            pop(dst);
            pop(dst);
            require(retry(loop, tries) && a.rob().in_flight() == 1 && a.rlen() > a.rpos(),
                    "later receive spent old gate");
#else
            append(a, {"MGET", k, l});
            for (uint32_t i = 0; i < 4; ++i) pop(dst);
            require(retry(loop, tries) && a.rob().in_flight() == 2 && a.rlen() == a.rpos(),
                    "what came while the frame waited goes along");
            for (uint32_t i = 4; i < filled; ++i) pop(dst);
            complete(s, loop, 2);
            receipt(s, loop, a, "*2\r\n$-1\r\n$-1\r\n", 2);
#endif
        } else {
            pop(dst);
            append(b, {"SET", test == "blocked" ? k : m, "v"});
            parse(loop, b);
            if (test == "blocked")
                require(!b.rob().in_flight() && b.capacity_wait() && dst.task_free_slots(0) == 1,
                        "younger write spent oldest two-slot floor");
            else require(b.rob().in_flight() == 1, "disjoint or genuine surplus stalled");
        }
        loop.capacity_wait_forget(&a);
        loop.capacity_wait_forget(&b);
    }
    static void second(Server& s) {
        auto a = key_on(s, 0, "a"), b = key_on(s, 1, "b"), d = key_on(s, 2, "d");
        require(local(s, {"SADD", a, "x"}) == ":1\r\n" &&
                local(s, {"SADD", b, "x"}) == ":1\r\n", "source sets");
        Client caller(-1);
        caller.set_id(777);
        Request request({"SINTERSTORE", d, a, b});
        ScatterArenaPool pool;
        ScatterDispatch dispatch;
        require(xshard_prepare(s, request.op, pool, 0, caller.id(), dispatch) ==
                    ScatterPrepare::Ready, "scatter");
        auto& state = *dispatch.state;
        state.now_cut_ms = now_realtime_ms();
        require(state.two_hop && state.phase == 1, "two waves");
        Ring ring;
        auto& dst = s.thread(s.worker_of_shard(2));
        const auto n = state.nsub;
        for (unsigned i = 0; i < n; ++i) {
            const auto sid = state.groups[i].shard;
            auto& src = s.thread(s.worker_of_shard(sid));
            Task t{&caller, 0, sid, &state};
            require(xshard_execute(t, s.shard(sid), request.op, src.id()) ==
                    ScatterTaskResult::Complete, "source fragment");
            if (i + 1 == n) fill(dst, src);
            auto result = xshard_complete(s, src, ring, t, request.op);
            require(result == ScatterFinish::Waiting && state.final_reply != FinalReply::QueueFull,
                    "full phase two produced a terminal reply");
            if (i + 1 != n) continue;
            require(dst.task_free_slots(src.id()) == 0, "no partial append");
#ifndef F2_BASE
            require(src.task_line().waves == &state && !src.take_task_room(),
                    "last source parked on the requested lane");
#endif
            pop(dst);
#ifndef F2_BASE
            require(src.take_task_room() && !src.take_task_room(), "one destination wake");
#endif
            // Drive a real owner retry turn after exactly one drain.
            ExLoop loop;
            loop.self_ = &src;
            loop.srv_ = &s;
            loop.service_stale_forwards();
        }
        unsigned seen = 0;
        dst.drain_tasks_unmasked([&](const Task& t) {
            if (!t.client) return;
            require(t.scatter == &state && t.shard == 2 && ++seen == 1, "one destination");
            require(xshard_execute(t, s.shard(2), request.op, dst.id()) ==
                    ScatterTaskResult::Complete, "destination fragment");
            require(xshard_complete(s, dst, ring, t, request.op) == ScatterFinish::Final,
                    "destination terminal");
        });
        require(seen == 1, "second wave did not resume");
        assemble_final(caller, request.op, state, nullptr, nullptr, nullptr);
        require(request.reply() == ":1\r\n" && local(s, {"SCARD", d}) == ":1\r\n",
                "one integer reply and one stored set");
        xshard_destroy(&state, pool, 0);
    }
    static void script(Server& s) {
        auto& lane = s.multi_retry_lane(0);
        Client c(-1);
        c.set_id(9);
        for (unsigned round = 0; round <= UINT8_MAX; ++round) {
            ScatterState states[4];
            for (auto& st : states) {
                st.server = &s;
                st.owner_io = 0;
                require(script_window_admit(st), "last script slot");
            }
            require(!script_window_wait(s, 0, c), "FIFO while full");
            for (auto& st : states) script_window_release(st);
            require(script_window_wait(s, 0, c), "FIFO after release");
            script_window_forget(s, 0, c);
            require(!lane.script_admission && !lane.script_releases.load(), "count and FIFO reset");
        }
    }
    static void demotion(Server& s) {
        ExLoop ex;
        IoLoop io;
        ex.srv_ = io.srv_ = &s;
        ex.self_ = io.self_ = &s.thread(0);
        ex.read_local_.impl = std::make_unique<ReadLocalExImpl>();
        auto& lane = ex.read_local_impl();
        lane.lane = std::make_unique<ReadLocalExImpl::LaneEntry[]>(kInboxSlots);
        lane.lane_fallbacks = std::make_unique<ReadLocalFallbackReason[]>(kInboxSlots);
        io.fused_executor_ = &ex;
        io.refresh_notify_config();
        io.read_local_bookkeeping_ = true;
        ex.bind_fused_completion(nullptr, [](void*, Client*) {});
        Client c(-1);
        client(io, c, 1);
        c.rob().set_read_local_arm_stats(io.self_->read_local_arm_stats_or_null());
        const auto key = key_on(s, 0, "prefix");
        const auto n = s.nshards();
        for (unsigned i = 0; i <= n; ++i) append(c, {"GET", key});
        parse(io, c);
        require(lane.lane_count == n + 1 && c.rob().pending_read_local_count() == n + 1,
                "armed n+1 pending reads");
        auto& dst = s.thread(s.worker_of_shard(0));
        const auto k = dst.task_free_slots(0);
        append(c, {"SET", key, "value"});
        parse(io, c);
        require(c.has_input() && c.rob().pending_read_local_count() == 1 &&
                k - dst.task_free_slots(0) == n, "one H-bounded prefix before parked write");
        parse(io, c);
        require(c.rpos() == c.rlen() && !c.rob().has_pending_read_local() &&
                k - dst.task_free_slots(0) == n + 2, "suffix then the write");
        unsigned seen = 0;
        dst.drain_tasks_unmasked([&](const Task& t) {
            require(t.client == &c && t.op_id == seen++, "FIFO demotion");
        });
        ex.compact_local_read_tombstones();
        require(seen == n + 2 && !lane.lane_count && !lane.lane_demotion_demand,
                "no borrowed reservation or stale local handle");
    }
    static void held(Server& s, bool barrier) {
        IoLoop io;
        io.srv_ = &s;
        io.self_ = &s.thread(0);
        Client c(-1);
        client(io, c, 3);
        Op* op = c.rob().acquire<false>();
        require(op, "reserved retry ROB");
        c.rob().publish();
        MultiExecState prev;
        prev.client = &c;
        prev.server = &s;
        prev.owner_io = 0;
        prev.exec_op_id = 0;
        prev.doomed = true;
        prev.finalized.store(true);
        if (barrier) s.set_snapshot_atomic_barrier(true);
        multi_bind_retry_lane(s, 0);
#ifndef F2_BASE
        // No refusal waits for a time. Without memory for another attempt the EXEC says so.
        if (!barrier) {
            c.mark_closing(Client::CloseCause::Lost);
            multi_enqueue_retry(prev);
            require(multi_owner_pass_entry(io) && op->state.load() == OpState::Done &&
                    !io.multi_wait_, "an attempt that nothing holds must not stay in line");
            return;
        }
#endif
        multi_enqueue_retry(prev);
        require(!multi_owner_pass_entry(io) && !s.multi_retry_lane(0).head.load(),
                "held retry counted as work or remained runnable");
        require(!multi_owner_pass_entry(io), "unchanged retry kept IO busy");
#ifndef F2_BASE
        io.self_->arm_blocked();
        require(!io.capacity_credit_ready(), "arm while snapshot still holds");
        s.set_snapshot_atomic_barrier(false);
        require(io.capacity_credit_ready(), "release before the final park check");
        io.self_->clear_blocked();
        s.set_snapshot_atomic_barrier(true);
#endif
        // M10 retries on an orderly half-close. Only transport loss abandons EXEC.
        c.mark_closing(Client::CloseCause::Lost);
        require(multi_owner_pass_entry(io) && op->state.load() == OpState::Done,
                "transport loss must retire a sleeping attempt");
        s.set_snapshot_atomic_barrier(false);
    }
#ifndef F2_BASE
#include "v13_f2_turns.inc"
#endif
    static void geometry(Server& s) {
        auto& dst = s.thread(0);
        const auto k = std::bit_ceil(std::max(s.nshards(), s.nthreads() *
                                              std::numeric_limits<uint32_t>::digits));
        require(dst.task_free_slots(0) == k, "K must follow B, destinations and maximum bundle");
    }
    static void wrap(Server& s) {
        auto& dst = s.thread(0);
        fill(dst, dst, dst.task_free_slots(0) - 1);
        require(!dst.reserve_task_slots(0, UINT32_MAX), "wrapped demand reserved physical room");
    }
};
}

int main(int argc, char** argv) {
    require(argc == 2, "one schedule");
    const std::string test = argv[1];
    require(command_registry_init(false), "command registry");
    Config cfg;
    cfg.databases = 1;
    cfg.shards = test == "wide" ? 128 : (test.starts_with("crowd") || test == "cold" ? 32 : 16);
    cfg.thread_mode = ThreadMode::Fused;
    cfg.key_lb = cfg.client_lb = cfg.read_local = 0;
    cfg.read_local = test == "demotion" || test == "rlmix";
    cfg.atomic = test == "second" ? 0 : 1;
    cfg.save.clear();
    Server s;
    CoreConcurrencyTest::init(s, cfg);
    command_bind_server(&s);
    std::string error;
    require(acl_initialize(s, cfg, error), "ACL");
#ifndef F2_BASE
    if (test == "holder" || test == "negative") CoreConcurrencyTest::holder(s, test == "negative");
    else if (test == "move") CoreConcurrencyTest::move(s);
    else if (test == "self") CoreConcurrencyTest::self_repost(s);
    else if (test == "age") CoreConcurrencyTest::age(s);
    else if (test == "close") CoreConcurrencyTest::close_storm(s);
    else if (test == "rlmix") CoreConcurrencyTest::rlmix(s);
    else if (test == "flush") CoreConcurrencyTest::flush(s);
    else if (test == "cold") CoreConcurrencyTest::cold_warm(s);
    else if (test == "lost") CoreConcurrencyTest::lost_credit(s);
    else if (test == "paused") CoreConcurrencyTest::paused_window(s);
    else if (test == "stale") CoreConcurrencyTest::stale(s);
    else if (test == "crowd342") CoreConcurrencyTest::crowd(s, 342, 1);
    else if (test == "crowd512") CoreConcurrencyTest::crowd(s, 512, 2);
    else if (test == "wide") CoreConcurrencyTest::crowd(s, 2, 1);
    else
#endif
    if (test == "second") CoreConcurrencyTest::second(s);
    else if (test == "script") CoreConcurrencyTest::script(s);
    else if (test == "barrier" || test == "deadline") CoreConcurrencyTest::held(s, test == "barrier");
    else if (test == "demotion") CoreConcurrencyTest::demotion(s);
    else if (test == "geometry") CoreConcurrencyTest::geometry(s);
    else if (test == "wrap") CoreConcurrencyTest::wrap(s);
    else CoreConcurrencyTest::line(s, test);
    acl_shutdown();
    std::printf("PASS %s\n", test.c_str());
}
