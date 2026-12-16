// One receive of eight 8-key MSETs. Force the credit boundary, then return
// credits between IO passes. No listener, worker threads, sleeps or traffic.
#include "src/core/io_loop.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <sched.h>
#include <string>

namespace tomo {
struct CoreConcurrencyTest {
    static void require(bool ok, const char* why) {
        if (!ok) {
            std::fprintf(stderr, "FAIL mset batch: %s\n", why);
            std::exit(1);
        }
    }
    static constexpr unsigned owners = 8, window = 1024, depth = 8;
    Server server;
    std::unique_ptr<FusedExLoop[]> loops{new FusedExLoop[owners]};
    IoLoop io;
    unsigned held = 0;
    wblat::Thread* wb;

    explicit CoreConcurrencyTest(bool reorder) {
        cpu_set_t cpus;
        CPU_ZERO(&cpus);
        require(sched_getaffinity(0, sizeof(cpus), &cpus) == 0, "affinity");
        std::string domain;
        unsigned count = 0;
        for (int cpu = 0; cpu < CPU_SETSIZE && count < owners; ++cpu) {
            if (!CPU_ISSET(cpu, &cpus)) continue;
            if (count++) domain += '+';
            domain += std::to_string(cpu);
        }
        require(count == owners && server.topo_.declare(domain.c_str()) &&
                    server.placement_.build_fused(server.topo_, nullptr) &&
                    server.placement_.reserve_runtime_roles(owners), "fused placement");
        Config cfg;
        cfg.thread_mode = ThreadMode::Fused;
        cfg.databases = kSingleDatabase ? 1 : 16;
        cfg.shards = 256;
        cfg.atomic = cfg.read_local = 1;
        cfg.reorder = reorder;
        cfg.strict_order = kStrictBuild;
        cfg.wb_policy = 2;
        cfg.key_lb = cfg.client_lb = cfg.flip_auto = 0;
        cfg.save.clear();
        require(server.init(cfg) && server.atomic_credit_pool() == window, "derived window");
        command_bind_server(&server);
        for (unsigned i = 0; i < owners; ++i) {
            auto& thread = server.thread(i);
            require(thread.init_task_inbox_local_fused() && loops[i].init(&server, &thread, true),
                    "owner with private mailbox");
            loops[i].activate_fused();
            loops[i].bind_fused_completion(nullptr, [](void*, Client*) {});
            loops[i].refresh_live_config();
        }
        io.srv_ = &server;
        io.self_ = &server.thread(0);
        io.fused_executor_ = &loops[0];
        io.strict_order_ = kStrictBuild;
        io.refresh_notify_config();
        io.cache_writeback_config();
        wb = server.wb_group_thread(0);
        require(wb && io.wb_group_policy() && io.read_local_bookkeeping_, "policy 2 and read-local");
    }
    ~CoreConcurrencyTest() {
        require(!held && server.atomic_inflight() == 0 && server.atomic_credit_pool() == window &&
                    !server.atomic_credit_debt(), "all normal and borrowed credits returned");
        for (unsigned i = 0; i < server.nshards(); ++i)
            server.shard(i).store().atomic_shutdown_release_records();
        io.scatter_pool_.reap_deferred(UINT32_MAX);
        for (unsigned i = 0; i < owners; ++i) loops[i].read_local_impl().deferred.drain_shutdown();
        command_bind_server(nullptr);
    }
    void fill() {
        uint64_t token;
        while (server.atomic_try_admit(1, token)) ++held;
        require(held == window && server.atomic_inflight() == window, "window full");
    }
    void release(unsigned n) {
        require(n <= held, "release only peer credits");
        held -= n;
        while (n--) server.atomic_retire_group(1, 1);
    }
    void receive(Client& c, unsigned id, unsigned frames) {
        c.set_id(id);
        c.set_ifid_thread(0);
        c.set_wb_slot(io.self_->assign_wb_slot(&c));
        std::string wire;
        for (unsigned f = 0; f < frames; ++f) {
            wire += "*17\r\n$4\r\nMSET\r\n";
            for (unsigned k = 0; k < 8; ++k) {
                const auto key = "batch-" + std::to_string(id) + "-" + std::to_string(f) +
                                 "-" + std::to_string(k);
                wire += "$" + std::to_string(key.size()) + "\r\n" + key + "\r\n$64\r\n" +
                        std::string(64, 'a' + f) + "\r\n";
            }
        }
        require(wire.size() <= c.rcap(), "one positive receive completion");
        std::memcpy(c.rbuf(), wire.data(), wire.size());
        if (server.cfg().reorder) io.r7_on_recv<false, false, true>(&c, wire.size());
        else io.on_recv<false, false, true>(&c, wire.size());
    }
    void parse(Client* c) {
        if (server.cfg().reorder) io.r7_parse_entry<false, kGenthreadIfidBatchOps>(c);
        else io.parse_entry<false, kGenthreadIfidBatchOps>(c);
    }
    void visit(Client& c) {
        if (c.atomic_backpressure()) script_window_resume(server, io.scatter_pool_, 0, c);
        if (!c.parse_backpressure() && c.rpos() < c.rlen()) parse(&c);
    }
    // Advance the same monotonic cut the IO takes once at pass entry.
    // No wall-clock sleeps. Test the 4 ms bound independently of the code.
    static constexpr unsigned grace_us = 4'000;
    void retry(unsigned elapsed_us = 1) {
        io.wb_clock_.now_us += elapsed_us;
        io.wb_clock_.park_wait_us = UINT32_MAX;
        io.capacity_wait_retry([&](Client* c) { parse(c); });
    }
    void retire(Client& c) {
        auto& rob = c.rob();
        for (unsigned pass = 0; pass < 64 && !rob.quiesced(); ++pass) {
            for (unsigned i = 0; i < owners; ++i) {
#if TOMO_STRICT_BUILD
                server.ord_poll(i);
#endif
                auto& loop = loops[i];
                loop.service_multi_retries();
                loop.service_atomic_deferred();
                loop.service_xshard_retries();
                loop.service_ordered_deferred();
                if (server.cfg().reorder) loop.r7_drain_tasks<>(true);
                else loop.drain_tasks(true);
                loop.flush_xshard_commits();
            }
#if TOMO_STRICT_BUILD
            const auto saved = rob_drain_cut;
            rob_drain_cut = {&rob, io.strict_retire_limit(c)};
#endif
            rob.drain([&](Op& op) {
                require(op.has_scatter_state() && op.wb_group_valid, "real grouped scatter");
                xshard_retire(server, *io.self_, io.ring_, c, op, io.scatter_pool_, 0,
                              nullptr, nullptr, nullptr);
            });
#if TOMO_STRICT_BUILD
            rob_drain_cut = saved;
            order::wake_retired(server.strict_iop(), c, 0);
#endif
        }
        require(rob.quiesced() && !c.has_atomic_group_io(), "bounded owner completion and retire");
    }
    void finish(Client& c) {
        retire(c);
        for (unsigned pass = 0; c.rpos() < c.rlen() && pass < depth; ++pass) {
            retry();
            visit(c);
            retire(c);
        }
        require(c.rpos() == c.rlen(), "all input consumed");
        io.capacity_wait_forget(&c);
        io.active_.erase(&c);
        io.self_->release_wb_slot(c.wb_slot());
    }
    void grouping() {
        Client c(-1);
        fill();
        receive(c, 1, depth);
        visit(c);  // the same pass's active visit, still before retirement
        const auto first = c.rob().dispatch_id();
        release(depth);
        retry();
        visit(c);
        release(held);
        finish(c);
        std::printf("MSET strict=%d db0=%d reorder=%d receives=1 first=%llu requests=%llu groups=%llu\n",
                    kStrictBuild, kSingleDatabase, server.cfg().reorder, (unsigned long long)first,
                    (unsigned long long)wb->counters[wblat::Requests],
                    (unsigned long long)wb->counters[wblat::Groups]);
        require(c.rob().flush_id() == depth && wb->counters[wblat::Requests] == depth,
                "eight MSETs retire exactly once");
        if constexpr (kStrictBuild)
            require(first == 1 && wb->counters[wblat::Groups] == 5, "strict waiver and two-group cap");
        else
            require(!first && wb->counters[wblat::Groups] == 1,
                    "a retirement turn must restore one group for the buffered pipeline");
    }
    // Run a complete owner turn before the direct retirement helper can drain
    // anything. ReadLocal is armed, but MSET posts scatter tasks to the owners.
    void check_owner_path() {
        uint64_t ordinary = 0, reordered = 0;
        const bool reorder = server.cfg().reorder;
        require(server.atomic_inflight() != 0, "admitted MSET still needs retirement");
        for (unsigned i = 0; i < owners; ++i) {
            auto& loop = loops[i];
            auto& budget = server.fused_drain_budget(i);
            auto* scheduler = server.held_owner(i);
            require(!loop.read_local_impl().lane_count && !loop.flip_quiesced(),
                    "in-flight scatter blocks shard quiescence without local reads");
            const auto before = budget.batches.load();
            if (reorder) {
                require(scheduler, "reorder scheduler armed");
                const auto uniform = scheduler->counts[r7::UniformBatches];
                loop.r7_fused_baseline_pass();
                reordered += scheduler->counts[r7::UniformBatches] - uniform;
                require(!scheduler->size && !scheduler->counts[r7::HeldPeak] &&
                            !scheduler->snapshot[r7::HeldNow].load(),
                        "MSET neither enters held reads nor publishes a shard-move veto");
            } else {
                loop.fused_baseline_pass();
            }
            ordinary += budget.batches.load() - before;
        }
        require(reorder ? reordered && !ordinary : ordinary && !reordered,
                "only the selected owner drain receives MSET batches");
    }
    void sustained() {
        // A peer keeps the window full for several passes. Both the FIFO
        // and active visits occur on each pass, with no additional input.
        Client c(-1);
        fill();
        const auto stalls = server.atomic_window_stalls(), over = server.atomic_window_over();
        const auto requests = wb->counters[wblat::Requests], groups = wb->counters[wblat::Groups];
        receive(c, 7, depth);
        require(server.atomic_window_stalls() > stalls && c.capacity_wait(),
                "receive actually hit the full window");
        for (unsigned pass = 1; pass <= 7; ++pass) {
            retry(500);
            visit(c);
            require(c.capacity_wait() && c.rob().dispatch_id() == unsigned(kStrictBuild) &&
                        server.atomic_inflight() == window + unsigned(kStrictBuild) &&
                        server.atomic_window_over() == over + unsigned(kStrictBuild),
                    "no premature waiver during sustained pressure, strict stays immediate");
#if !TOMO_STRICT_BUILD
            require(!c.rpos() && c.batch_wait() && c.rob().quiesced() &&
                        wb->counters[wblat::Groups] == groups, "no consumed input or early group");
            io.self_->atomic_admission_state().credit_wait = false;  // pre-park sweep
            io.capacity_batch_park();
            const auto remaining = grace_us - pass * 500;
            require(io.self_->atomic_admission_state().credit_wait &&
                        io.wb_clock_.park_wait_us == remaining &&
                        io.idle_timeout_ms(io.wb_clock_.now_us) == (remaining + 999) / 1000,
                    "idle IO arms the credit wake and keeps the original deadline");
#endif
        }
        release(depth);
        retry();  // still inside the grace period, before any active visit
        if constexpr (!kStrictBuild)
            require(c.rpos() == c.rlen() && !c.capacity_wait() && c.rob().dispatch_id() == depth &&
                        server.atomic_window_over() == over && !server.atomic_credit_debt(),
                    "normal credits immediately admit the whole run at FIFO retry");
        release(held);
        check_owner_path();
        finish(c);
        const auto count = wb->counters[wblat::Groups] - groups;
        require(c.rob().flush_id() == depth && wb->counters[wblat::Requests] - requests == depth &&
                    count == (kStrictBuild ? 5 : 1), "late credits preserve grouping and retirement");
        std::printf("MSET sustained strict=%d db0=%d reorder=%d receives=1 full_passes=7 "
                    "requests=%u groups=%llu\n", kStrictBuild, kSingleDatabase, server.cfg().reorder,
                    depth, (unsigned long long)count);
    }
#if !TOMO_STRICT_BUILD
    void strict_parser() {
        // The default image also contains the strict-order parser. It fences
        // the second frame on the first, so waiting cannot grow this group.
        Client c(-1);
        io.strict_order_ = true;
        fill();
        const auto over = server.atomic_window_over();
        receive(c, 11, 2);
        require(c.rob().dispatch_id() == 1 && !c.batch_wait() &&
                    server.atomic_window_over() == over + 1,
                "strict parser takes the immediate waiver for a buffered run");
        release(held);
        finish(c);
        require(c.rob().flush_id() == 2, "strict parser retires both frames");
        io.strict_order_ = false;
    }
    void lost_retry() {
        // Both queue members see room. A different IO takes the credit
        // before the oldest parses. Neither deadline may restart.
        Client a(-1), b(-1);
        fill();
        const auto over = server.atomic_window_over(), waits = server.io_capacity_waits();
        receive(a, 8, 2);
        retry(1'000);
        receive(b, 9, 2);
        release(1);
        io.wb_clock_.now_us += 2'999;
        unsigned attempts = 0;
        io.capacity_wait_retry([&](Client* c) {
            require(c == &a && ++attempts == 1, "oldest alone retries the freed credit");
            fill();
            parse(c);
        });
        visit(b);
        require(attempts == 1 && a.batch_wait() && b.batch_wait() && !a.rpos() && !b.rpos() &&
                    server.io_capacity_waits() == waits + 2 && server.atomic_window_over() == over,
                "lost retry leaves both positions intact one microsecond before expiry");
        retry();
        visit(b);
        require(a.rob().dispatch_id() == 1 && a.capacity_expired() && b.batch_wait() && !b.rpos(),
                "only the older waiter reaches its deadline");
        io.capacity_batch_park();
        require(io.wb_clock_.park_wait_us == 1'000, "park targets the younger waiter's deadline");
        retry(1'000);
        visit(b);
        require(io.capacity_waiters_.size() == 2 && io.capacity_waiters_.front().client == &a &&
                    b.rob().dispatch_id() == 1 &&
                    server.atomic_window_over() == over + 2 && server.atomic_credit_debt() == 2,
                "active visit gets the tail waiver despite a blocked head");
        release(held);
        finish(a);
        finish(b);
    }
    void retired_prefix() {
        Client c(-1);
        fill();
        release(1);
        const auto over = server.atomic_window_over(), groups = wb->counters[wblat::Groups];
        receive(c, 10, depth);
        require(c.capacity_wait() && c.atomic_backpressure() && c.rob().dispatch_id() == 1,
                "first refusal occurred while holding a group");
        retire(c);
        fill();  // another IO takes the returned credit
        retry(500);
        visit(c);
        require(c.batch_wait() && c.rob().quiesced() && c.rob().dispatch_id() == 1,
                "already queued suffix gets the remaining grace after retirement");
        release(depth - 1);
        retry(500);
        require(c.rob().dispatch_id() == depth && wb->counters[wblat::Groups] == groups + 2 &&
                    server.atomic_window_over() == over, "suffix forms one group on normal credits");
        release(held);
        finish(c);
    }
#endif
    void progress() {
        // A peer keeps every regular credit. A repeated refusal at the head
        // must neither lose its place nor suppress the tail's active visit.
        Client a(-1), b(-1), single(-1);
        const auto over = server.atomic_window_over(), waits = server.io_capacity_waits();
        fill();
        receive(a, 2, 2);
        receive(b, 3, 2);
        visit(a);
        visit(b);
        require(io.capacity_waiters_.size() == 2 && io.capacity_waiters_.front().client == &a &&
                    io.capacity_waiters_.back().client == &b && server.io_capacity_waits() == waits + 2,
                "FIFO arrival order, no duplicate joins");
        if constexpr (!kStrictBuild)
            require(!a.rpos() && !b.rpos() && a.rob().quiesced() && b.rob().quiesced(),
                    "no input or ROB publication before the next pass");
        receive(single, 4, 1);
        require(single.rob().dispatch_id() == 1 && !single.capacity_wait(),
                "no delay for an isolated frame");
        retry(grace_us);
        require(a.rob().dispatch_id() == 1 && io.capacity_waiters_.size() == 2 &&
                    io.capacity_waiters_.front().client == &a &&
                    b.rob().dispatch_id() == unsigned(kStrictBuild),
                "oldest gets the first retry, repeated refusal retains its place");
        visit(b);
        retry();
        visit(a);
        visit(b);
        require(b.rob().dispatch_id() == 1 && a.rob().dispatch_id() == 1 &&
                    server.atomic_window_over() == over + 3 && server.atomic_credit_debt() == 3 &&
                    server.atomic_inflight() == window + 3 && server.io_capacity_waits() == waits + 2,
                "one waiver each, including behind a blocked FIFO head");
        retire(a);
        retry();
        require(a.rob().dispatch_id() == 2 && !a.capacity_wait() && b.capacity_wait(),
                "first suffix admitted on its own retirement without fresh input");
        retire(b);
        retry();
        require(b.rob().dispatch_id() == 2 && io.capacity_waiters_.empty() &&
                    server.atomic_window_over() == over + 5,
                "tail completes with no returned peer credits");
        finish(a);
        finish(b);
        finish(single);
        release(held);
    }
    void barrier() {
        Client c(-1);
        fill();
        const auto over = server.atomic_window_over();
        if constexpr (kStrictBuild) server.set_snapshot_atomic_barrier(true);
        receive(c, 5, 2);
        if constexpr (!kStrictBuild) server.set_snapshot_atomic_barrier(true);
        retry(grace_us);  // the barrier itself must refuse an otherwise due waiver
        visit(c);
        require(c.capacity_wait() && !c.rpos() && c.rob().quiesced() &&
                    server.atomic_window_over() == over, "snapshot barrier blocks every waiver");
        server.set_snapshot_atomic_barrier(false);
        retry();
        require(c.rob().dispatch_id() == 1 && server.atomic_window_over() == over + 1,
                "resume promptly when only the window remains full");
        release(held);
        finish(c);
    }
    void ceiling() {
        // Model distinct peer connections using every available waiver.
        Client c(-1);
        fill();
        uint64_t token;
        for (unsigned i = 0; i < window; ++i) {
            require(server.atomic_admit_over(1, token), "fill bounded waiver reserve");
            ++held;
        }
        const auto over = server.atomic_window_over();
        receive(c, 6, 2);
        retry(grace_us);  // test the hard ceiling after the batching wait expires
        visit(c);
        require(c.capacity_wait() && !c.rpos() && c.rob().quiesced() &&
                    server.atomic_inflight() == 2 * window && server.atomic_credit_debt() == window &&
                    server.atomic_window_over() == over, "no overshoot beyond twice the limit");
        release(1);
        retry();
        require(c.rob().dispatch_id() == 1 && server.atomic_inflight() == 2 * window &&
                    server.atomic_window_over() == over + 1, "one freed waiver admits one frame");
        release(held);
        finish(c);
    }
    void queue_cleanup() {
        if constexpr (kStrictBuild) return;
        // Exercise the queue side of a lost admission CAS with room remaining.
        // An unrelated ordinary join behind it must remain runnable.
        Client batch(-1), other(-1);
        const auto waits = server.io_capacity_waits();
        batch.hold_batch();
        io.capacity_wait_join(&batch);
        require(batch.parse_backpressure() && server.io_capacity_waits() == waits,
                "a retry with room cannot arm the BUGS9 full-capacity witness");
        io.capacity_wait_join(&other);
        require(!other.parse_backpressure() && server.io_capacity_waits() == waits + 1,
                "ordinary capacity waiter remains independently runnable");
        io.capacity_wait_forget(&batch);  // close or migration before the pass
        require(!batch.parse_backpressure() && !batch.capacity_wait() && !batch.capacity_expired(),
                "no stale hold after leaving this IO");
        retry(grace_us);
        require(io.capacity_waiters_.empty() && !other.capacity_wait() && !other.capacity_expired(),
                "empty waiter and deadline flag removed");
    }
    static void run(bool reorder) {
        CoreConcurrencyTest test(reorder);
        wblat::Binding binding(test.wb);
        test.grouping();
        test.sustained();
#if !TOMO_STRICT_BUILD
        test.lost_retry();
        test.retired_prefix();
        test.strict_parser();
#endif
        test.progress();
        test.barrier();
        test.ceiling();
        test.queue_cleanup();
    }
};
}  // namespace tomo

int main() {
    tomo::g_ring_epoll_mode = true;  // eventfd mailboxes only, no kernel receives or sends
    tomo::CoreConcurrencyTest::require(tomo::command_registry_init(false), "command registry");
    for (bool reorder : {true, false}) tomo::CoreConcurrencyTest::run(reorder);
    std::puts("PASS mset batch");
}
