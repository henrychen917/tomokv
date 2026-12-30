// Force full windows and competing admissions between IO passes. The
// embedded dispatch tests also measure prefixes for mixed pipelines.
// No listener, worker threads, sleeps or traffic.
#include "tests/fixed_window.h"
#ifdef TOMO_MSET_REPLAY
#include "src/core/io_loop.h"
// Detect any return to per-fragment progress probes in the real owner loop.
#define xshard_drain_progress checked_drain_progress
#define xshard_prepare_head checked_prepare_head
#include "src/cmd/xshard.cc"
#undef xshard_prepare_head
#undef xshard_drain_progress
// F1 refuses a parsed head before it can draw a fan-out cut. Count
// the real refusals independently of the snapshot counters.
static thread_local unsigned full_attempts;
tomo::ScatterPrepare tomo::xshard_prepare_head(Server& s, Client& c, Op& op, ScatterArenaPool& pool,
                                               uint32_t io, ScatterDispatch& dispatch,
                                               uint32_t consumed, ScatterRoom& room) {
    const auto result = checked_prepare_head(s, c, op, pool, io, dispatch, consumed, room);
    if (room.full && result == ScatterPrepare::Backpressure) ++full_attempts;
    return result;
}
static thread_local unsigned progress_calls;
bool tomo::xshard_drain_progress(const Task& task) {
    ++progress_calls;
    return checked_drain_progress(task);
}
static thread_local const uint64_t* batch_clock;
extern "C" int __real_clock_gettime(clockid_t, timespec*);
extern "C" int __wrap_clock_gettime(clockid_t id, timespec* ts) {
    if (id != CLOCK_MONOTONIC || !batch_clock) return __real_clock_gettime(id, ts);
    const auto ns = *batch_clock;
    ts->tv_sec = ns / 1'000'000'000;
    ts->tv_nsec = ns % 1'000'000'000;
    return 0;
}
#elif defined(TOMO_MSET_EMBED)
#include "src/cmd/xshard.cc"
#else
#include "src/core/io_loop.h"
#endif
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <sched.h>
#include <string>
#include <vector>
#include "tests/post_from.h"

namespace tomo {
struct CoreConcurrencyTest {
    static void require(bool ok, const char* why) {
        if (!ok) {
            std::fprintf(stderr, "FAIL mset batch: %s\n", why);
            std::exit(1);
        }
    }
#ifdef TOMO_MSET_EMBED
    static constexpr unsigned max_owners = 16;
#else
    static constexpr unsigned max_owners = 8;
#endif
    static constexpr unsigned depth = 8;
    const unsigned owners;
    const unsigned window = 256;
    uint32_t keys() { return server.thread(0).atomic_admission_state().keys; }
    Server server;
    std::unique_ptr<FusedExLoop[]> loops{new FusedExLoop[owners]};
    IoLoop io;
    unsigned held = 0;
    wblat::Thread* wb;

    explicit CoreConcurrencyTest(bool reorder, bool local = true, unsigned workers = max_owners,
                                 bool atomic = true, unsigned shards = 256) : owners(workers) {
        require(workers <= max_owners, "fixture owner arrays fit");
        cpu_set_t cpus;
        CPU_ZERO(&cpus);
        require(sched_getaffinity(0, sizeof(cpus), &cpus) == 0, "affinity");
        std::string domain;
        std::vector<int> allowed;
        for (int cpu = 0; cpu < CPU_SETSIZE && allowed.size() < owners; ++cpu) {
            if (!CPU_ISSET(cpu, &cpus)) continue;
            if (!allowed.empty()) domain += '+';
            domain += std::to_string(cpu);
            allowed.push_back(cpu);
        }
        // This driver steps the owners serially. Preserve all 16 logical CAS
        // participants even on a smaller CPU set, using only allowed CPUs.
        require(!allowed.empty(), "at least one allowed CPU");
        std::string placement;
        for (unsigned i = 0; i < owners; ++i) {
            if (i) placement += ',';
            placement += "ifid@" + std::to_string(allowed[i % allowed.size()]);
        }
        require(server.topo_.declare(domain.c_str()) &&
                    server.placement_.build_fused(server.topo_, placement.c_str()) &&
                    server.placement_.total_threads() == owners, "fused placement");
        Config cfg;
        cfg.thread_mode = ThreadMode::Fused;
        cfg.databases = kSingleDatabase ? 1 : 16;
        cfg.shards = shards;
        cfg.atomic = atomic;
        cfg.read_local = local;
        cfg.reorder = reorder;
        cfg.strict_order = kStrictBuild;
        cfg.key_lb = cfg.client_lb = 0;
        cfg.save.clear();
        require(server.init(cfg), "server init");
        fixed_window(server, window);
        command_bind_server(&server);
        for (unsigned i = 0; i < owners; ++i) {
            auto& thread = server.thread(i);
            require(thread.init_task_inbox_local_fused(task_lane_slots(owners, shards)) &&
                        loops[i].init(&server, &thread),
                    "owner with private mailbox");
            if (local) thread.publish_read_local_quiescent(server.read_local_epoch());
            loops[i].activate_fused();
            if (local) thread.publish_read_local_quiescent(server.read_local_epoch());
            loops[i].bind_fused_completion(nullptr, [](void*, Client*) {});
            loops[i].refresh_live_config();
#ifdef TOMO_MSET_REPLAY
            // S2 isolates cold shapes. The continuation and weave checks
            // require an ordinary gather on every owner, including FIFO.
            auto& table = server.reorder_learning()->workers[i].table;
            server.reorder_learning()->workers[i].sampler = cost::Sampler(7);
            for (auto name : {"MGET", "MSET"})
                for (unsigned w = 0; w < cost::widths; ++w)
                    table.cells[command_lookup(Slice(name))->id * cost::widths + w].observe(0, 32);
#endif
        }
        io.srv_ = &server;
        io.self_ = &server.thread(0);
        io.fused_executor_ = &loops[0];
        // All owner turns run on this one physical thread. Only IO 0
        // parses local reads. Enter its TLS tenure once, after sink binding.
        if (local) io.self_->set_read_local_lane_active(true);
        io.refresh_notify_config();
        wb = server.wb_group_thread(0);
        require(wb && io.wb_group_policy() && bool(io.read_local_bookkeeping_) == local, "policy 2 and selected lane");
    }
    ~CoreConcurrencyTest() {
        require(!held && server.atomic_inflight() == 0 && !keys(),
                "all groups and keys returned");
        // As in fused shutdown, drain deferred objects while each shard
        // still has its retire sink. Repeated MSETs leave old values here.
        if (server.read_local_enabled()) {
            io.self_->set_read_local_lane_active(false);
            for (unsigned i = 0; i < owners; ++i) {
                auto& thread = server.thread(i);
                thread.require_read_local_quiescent();
                thread.publish_read_local_parked(server.read_local_epoch());
                loops[i].read_local_shutdown_drain();
            }
            for (unsigned i = 0; i < server.nshards(); ++i)
                server.shard(i).store().configure_read_local(false, {});
        }
        for (unsigned i = 0; i < server.nshards(); ++i)
            server.shard(i).store().atomic_shutdown_release_records();
        io.scatter_pool_.reap_deferred(UINT32_MAX);
        command_bind_server(nullptr);
    }
    void fill() {
        uint64_t token;
        while (server.atomic_try_admit(0, token, 1)) ++held;
        require(held == window && server.atomic_inflight() == window, "window full");
    }
    void release(unsigned n) {
        require(n <= held, "release only held keys");
        held -= n;
        while (n--) server.atomic_retire_group(0, 1);
    }
    void record_writes(Client& c) {
        // Disjoint groups may run together only when their keys were recorded before dispatch.
        if (kStrictBuild) return;
        if (server.read_local_enabled()) c.rob().start_write_record();
        else require(c.rob().start_open_writes(server.atomic_commit_drawn()), "track open writes");
    }
    void receive(Client& c, unsigned id, unsigned frames, bool repeat = false) {
        record_writes(c);
        c.set_id(id);
        c.set_ifid_thread(0);
        c.set_wb_slot(io.self_->assign_wb_slot(&c));
        std::string wire;
        for (unsigned f = 0; f < frames; ++f) {
            wire += "*17\r\n$4\r\nMSET\r\n";
            for (unsigned k = 0; k < 8; ++k) {
                const auto key = "batch-" + std::to_string(id) + "-" + std::to_string(repeat ? 0 : f) +
                                 "-" + std::to_string(k);
                wire += "$" + std::to_string(key.size()) + "\r\n" + key + "\r\n$64\r\n" +
                        std::string(64, 'a' + f) + "\r\n";
            }
        }
        size_t room;
        require(c.read_space(wire.size(), room, true) && room >= wire.size(),
                "one positive receive completion");
        std::memcpy(c.rbuf(), wire.data(), wire.size());
        if (server.cfg().reorder) io.r7_on_recv<false, false, true>(&c, wire.size());
        else io.on_recv<false, false, true>(&c, wire.size());
        visit(c);
    }
    void parse(Client* c) {
        if (server.cfg().reorder) io.r7_parse_entry<false, kGenthreadIfidBatchOps>(c);
        else io.parse_entry<false, kGenthreadIfidBatchOps>(c);
    }
    void visit(Client& c) {
        if (c.atomic_backpressure()) script_window_resume(server, io.scatter_pool_, 0, c);
        if (!c.parse_backpressure() && c.has_input()) parse(&c);
    }
    void retry() {
        io.capacity_wait_retry([&](Client* c) { parse(c); });
    }
    void retire(Client& c, const std::string* missing = nullptr) {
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
                if (server.cfg().reorder) {
                    loop.r7_drain_tasks<>(true);
                    loop.held_admit_all<false>(r7::BarrierAdmissions);
                } else loop.drain_tasks(true);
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
                if (missing) {
                    // Reconstruct the bytes writeback would emit for
                    // these non-borrowing replies, including coded OK.
                    op_materialise_code(op);
                    std::string reply;
                    if (op.direct_len) reply.append(op.direct, op.direct_len);
                    reply.append(op.reply.data(), op.reply.size());
                    require(reply == (op.cmd_name().eq_icase("mset") ? "+OK\r\n" : *missing),
                            "exact write and read replies");
                }
            });
            // Direct ROB drains bypass the writeback callback in IoLoop.
            if (rob.plain_hold().live())
                io.scatter_pool_.plain_hold_retire(server, rob.plain_hold(), rob.flush_id(),
                                                   rob.quiesced(), 0);
#if TOMO_STRICT_BUILD
            rob_drain_cut = saved;
            order::wake_retired(server.strict_iop(), c, 0);
#endif
        }
        require(rob.quiesced() && !c.has_atomic_group_io(), "bounded owner completion and retire");
    }
    void finish(Client& c) {
        retire(c);
        for (unsigned pass = 0; c.has_input() && pass < depth; ++pass) {
            retry();
            visit(c);
            retire(c);
        }
        require(!c.has_input(), "all input consumed");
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
            require(!first && wb->counters[wblat::Groups] == 4, "strict two-group cap after room");
        else
            require(!first && wb->counters[wblat::Groups] == 1,
                    "a retirement turn must restore one group for the buffered pipeline");
    }
    // Run a complete owner turn before the direct retirement helper can drain
    // anything. ReadLocal is armed, but MSET posts scatter tasks to the owners.
    void check_owner_path() {
        uint64_t gathered = 0, reordered = 0;
        const bool reorder = server.cfg().reorder;
        require(server.atomic_inflight() != 0, "admitted MSET still needs retirement");
        for (unsigned i = 0; i < owners; ++i) {
            auto& loop = loops[i];
            auto& budget = server.fused_drain_budget(i);
            auto* scheduler = server.held_owner(i);
            require(!loop.read_local_impl().lane_count && !loop.owner_quiesced(),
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
                require(!scheduler, "no R7 scheduler on the FIFO arm");
                loop.fused_baseline_pass();
            }
            gathered += budget.batches.load() - before;
        }
        // Both paths call S1's drain_round. R7 also folds each batch of
        // unstamped scatter tasks into its uniform counter.
        require(gathered && reordered == (reorder ? gathered : 0),
                "every MSET gather traversed the selected executor exactly once");
    }
    void sustained() {
        // A peer keeps the window full for several passes. Both the FIFO
        // and active visits occur on each pass, with no additional input.
        Client c(-1);
        fill();
        const auto stalls = server.atomic_window_stalls();
        const auto requests = wb->counters[wblat::Requests], groups = wb->counters[wblat::Groups];
        receive(c, 7, depth);
        require(server.atomic_window_stalls() > stalls && c.capacity_wait(), "armed refusal");
        for (unsigned pass = 1; pass <= 7; ++pass) {
            retry();
            visit(c);
            require(!c.rob().dispatch_id() && c.capacity_wait() && keys() == window,
                    "no bypass on active or FIFO pass");
        }
        release(1);
        retry();
        const auto opened = kStrictBuild ? 2u : depth;
        require(c.rob().dispatch_id() == opened && keys() == held + 8 * opened,
                "one returned key admits one complete eligible prefix");
        release(held);
        check_owner_path();
        finish(c);
        const auto count = wb->counters[wblat::Groups] - groups;
        require(c.rob().flush_id() == depth && wb->counters[wblat::Requests] - requests == depth &&
                    count == (kStrictBuild ? 4 : 1), "late credits preserve grouping and retirement");
        std::printf("MSET sustained strict=%d db0=%d reorder=%d receives=1 full_passes=7 "
                    "requests=%u groups=%llu\n", kStrictBuild, kSingleDatabase, server.cfg().reorder,
                    depth, (unsigned long long)count);
    }
#if !TOMO_STRICT_BUILD
    void one_inbox_slot() {
        const Slice key("press-inbox");
        const auto sid = server.router().shard_of(FlatStore::hash_key(key));
        auto& owner = server.thread(server.worker_of_shard(sid));
        auto& sig = io.self_->sig();
        const auto slots = owner.task_capacity(0);
        require(slots > 3 * depth + 1 && owner.task_free_slots(0) == slots,
                "ordinary lane starts empty");
        for (unsigned i = 0; i < slots; ++i)
            require(owner.post_task_quiet(0, Task{}, sig), "fill ordinary lane");
        owner.flush_task_notify(0, io.ring_, sig);
        Client a(-1), b(-1), c(-1);
        Client* const queue[] = {&a, &b, &c};
        std::string wire;
        for (unsigned i = 0; i < depth; ++i) wire += "SET press-inbox value\r\n";
        for (unsigned i = 0; i < 3; ++i) {
            auto* client = queue[i];
            client->set_id(60 + i);
            client->set_ifid_thread(0);
            client->set_wb_slot(io.self_->assign_wb_slot(client));
            std::memcpy(client->rbuf(), wire.data(), wire.size());
            client->commit_read(wire.size());
            parse(client);
            require(client->capacity_wait() && client->has_frame() && !client->rob().dispatch_id(),
                    "an ordinary inbox refusal keeps the frame unpublished");
        }
        const auto dummy = [](const Task& task) { require(!task.client, "only filler removed"); };
        // What A receives while it waits goes along with its turn. What it receives
        // once the turn has begun may not extend it. With exactly one released slot,
        // the physical order must be A^8 A B^8 C^8 A.
        constexpr char late[] = "SET press-inbox later\r\n";
        const auto receive_late = [&] {
            require(a.rlen() + sizeof(late) - 1 <= a.rcap(), "late receive fits");
            std::memcpy(a.rbuf() + a.rlen(), late, sizeof(late) - 1);
            a.commit_read(sizeof(late) - 1);
        };
        receive_late();
        constexpr unsigned turns = 3 * depth + 2;
        for (unsigned i = 0; i < turns; ++i) {
            require(owner.drain_tasks_capped<false, 1>(dummy) == 1 &&
                        owner.task_free_slots(0) == 1, "return just one ordinary slot");
            Client* next = i <= depth || i == turns - 1 ? &a : i <= 2 * depth ? &b : &c;
            require(!io.capacity_waiters_.empty() && io.capacity_waiters_.front().client == next,
                    "oldest frozen prefix at head");
            const auto before = next->rob().dispatch_id();
            retry();
            for (auto* client : queue) visit(*client);
            if (!i) receive_late();
            require(next->rob().dispatch_id() == before + 1 && !owner.task_free_slots(0) &&
                        a.rob().dispatch_id() + b.rob().dispatch_id() + c.rob().dispatch_id() == i + 1 &&
                        !server.atomic_inflight(), "one slot advances only the original prefix");
        }
        require(io.capacity_waiters_.empty(), "all original and late SETs admitted");
        for (unsigned i = turns; i < slots; ++i)
            require(owner.drain_tasks_capped<false, 1>(dummy) == 1, "exact filler suffix");
        auto& loop = loops[server.worker_of_shard(sid)];
        if (server.cfg().reorder) loop.r7_drain_tasks<>(true);
        else loop.drain_tasks(true);
        for (auto* client : queue) {
            auto& rob = client->rob();
            require(rob.drain([](Op& op) {
                require(!op.has_scatter_state() && op.arg(0).sv() == "SET", "ordinary SET completed");
            }) == depth + 2 * (client == &a) && rob.quiesced(), "each SET retired once");
            if (rob.plain_hold().live())
                io.scatter_pool_.plain_hold_retire(server, rob.plain_hold(), rob.flush_id(), true, 0);
            finish(*client);
        }
    }
    // Pressure, suffix and cohort schedules run through the same two
    // parsers in v13-x0-unit. Keep a separate close-before-retry here.
    void queue_cleanup() {
        Client batch(-1), other(-1);
        fill();
        receive(batch, 40, 2);
        receive(other, 41, 1);
        require(batch.capacity_wait() && other.capacity_wait(), "both heads parked");
        io.capacity_wait_forget(&batch);
        require(!batch.capacity_wait(), "no hold after leaving this IO");
        release(1);
        retry();
        require(!other.capacity_wait() && other.rob().dispatch_id() == 1 &&
                !batch.rob().dispatch_id() && io.capacity_waiters_.empty(), "successor advances alone");
        release(held);
        finish(other);
        io.active_.erase(&batch);
        io.self_->release_wb_slot(batch.wb_slot());
    }
#endif
    void pending_exec() {
        Client c(-1);
        c.set_id(31);
        c.set_ifid_thread(0);
        c.set_wb_slot(io.self_->assign_wb_slot(&c));
        unsigned slots[max_owners];
        for (unsigned i = 0; i < owners; ++i) {
            auto& owner = server.thread(i);
            slots[i] = owner.task_free_slots(0);
            require(slots[i] != 0, "EXEC owner starts empty");
            for (unsigned j = 0; j < slots[i]; ++j)
                require(owner.post_task_quiet(0, Task{}, io.self_->sig()), "fill EXEC inbox");
            owner.flush_task_notify(0, io.ring_, io.self_->sig());
        }
        constexpr char wire[] = "MULTI\r\nSET held x\r\nEXEC\r\n";
        std::memcpy(c.rbuf(), wire, sizeof(wire) - 1);
        c.commit_read(sizeof(wire) - 1);
        for (unsigned pass = 0; pass < 4 && !c.atomic_backpressure(); ++pass) {
            parse(&c);
            c.rob().drain([](Op& op) { require(!op.has_multi_state(), "only MULTI and QUEUED retire"); });
            if (c.rob().quiesced()) c.barrier_release_quiesced();
        }
        require(c.rob().dispatch_id() == 2 && c.atomic_backpressure() &&
                    c.capacity_wait() && multi_session_active(c) && !server.atomic_inflight() &&
                    !keys() && !server.atomic_apply_inflight(),
                "refused EXEC restored the session and released its credit");
        for (unsigned i = 0; i < owners; ++i)
            require(server.thread(i).drain_tasks([](const Task& task) {
                    require(!task.client, "no EXEC fragment leaked");
                }) == slots[i], "return all lane slots");
        fill();
        server.set_snapshot_atomic_barrier(true);
        retry();
        visit(c);
        require(c.rob().dispatch_id() == 2 && !server.atomic_apply_inflight(),
                "unpublished EXEC cannot cross a snapshot barrier");
        server.set_snapshot_atomic_barrier(false);
        retry();
        require(c.rob().dispatch_id() == 2 && c.capacity_wait() && multi_session_active(c) &&
                    !server.atomic_apply_inflight(), "EXEC must reacquire a credit after thaw");
        release(1);
        retry();
        require(c.rob().dispatch_id() == 3 && server.atomic_inflight() == window && keys() == window &&
                    server.atomic_apply_inflight() == 1 && !c.capacity_wait() && !multi_session_active(c),
                "one returned key publishes EXEC before the active walk");
        visit(c);
        release(held);
        for (unsigned pass = 0; pass < 64 && !c.rob().quiesced(); ++pass) {
            multi_owner_pass_entry(io);
            for (unsigned i = 0; i < owners; ++i) {
#if TOMO_STRICT_BUILD
                server.ord_poll(i);
#endif
                auto& loop = loops[i];
                loop.service_multi_retries();
                loop.service_atomic_deferred();
                loop.service_ordered_deferred();
                if (server.cfg().reorder) loop.r7_drain_tasks<>(true);
                else loop.drain_tasks(true);
                loop.flush_xshard_commits();
            }
            c.rob().drain([&](Op& op) {
                if (op.has_multi_state()) multi_retire_entry(io, c, op);
            });
        }
        require(c.rob().flush_id() == 3 && !server.atomic_inflight() &&
                    !server.atomic_apply_inflight(), "EXEC published and retired once");
        multi_close_entry(io, c);
        multi_owner_pass_entry(io);
        finish(c);
    }
    void barrier() {
        Client c(-1);
        server.set_snapshot_atomic_barrier(true);
        receive(c, 5, 2);
        retry();
        visit(c);
        require(c.capacity_wait() && c.has_input() && c.rob().quiesced() && !keys(),
                "barrier blocks even an empty worker");
        server.set_snapshot_atomic_barrier(false);
        retry();
        require(c.rob().dispatch_id() == 2 && keys() == 16, "both groups resume after barrier");
        finish(c);
    }
    // A live script makes even MSET take a group with atomic off. Give it a full
    // window and no completions. Only a queued frame gets a turn under W4.
    void forced_group() {
        Client c(-1);
        fill();
        server.set_atomic_enabled(false);
        server.script_intent_owners_.store(1);
        receive(c, 6, 1);
        auto& local = io.self_->atomic_admission_state();
        require(c.capacity_wait() && local.queued && !c.rob().dispatch_id() && keys() == held,
                "forced group joins the line even with atomic off");
        retry();
        require(c.capacity_wait() && !c.rob().dispatch_id(), "full window still holds the frame");
        // As on a cold worker with no timing sample, patience expires immediately.
        io.self_->window_patience().took_ns.store(0);
        server.set_snapshot_atomic_barrier(true);
        retry();
        require(c.capacity_wait() && !c.rob().dispatch_id(), "patience cannot waive a barrier");
        server.set_snapshot_atomic_barrier(false);
        retry();
        require(!c.capacity_wait() && c.rob().dispatch_id() == 1 && keys() == held + 8,
                "one forced group admitted while all older groups remain open");
        server.script_intent_owners_.store(0);
        release(held);
        finish(c);
        server.set_atomic_enabled(true);
    }
#ifdef TOMO_MSET_EMBED
    enum class Mix { Reads, Balanced, Writes };
    // Five depth-sized receives make an exact 9:1 possible even at depth 8.
    // Rotate the pairs so the third receive starts RRWW in both mixed cases.
    // A weighted random mix can contain adjacent writes. A fixed RRRRRRRRRW
    // pattern would never exercise the consecutive-MSET decision.
    void mix(Mix shape, unsigned pipe, unsigned width) {
        const bool reads = shape == Mix::Reads, writes = shape == Mix::Writes;
        const char* name = reads ? "9:1" : writes ? "MSET" : "1:1";
        const auto groups = wb->counters[wblat::Groups];
        const auto cuts = server.atomic_snapshot_completions(0);
        const auto refused = server.atomic_cut_window_refusals();
        const auto admits = io.self_->atomic_groups();
        const auto stalls = server.atomic_window_stalls();
        uint64_t peer;
        require(server.atomic_try_admit(1, peer, window), "independent worker fills its window");
        std::string keys[2][2 * max_owners];
        unsigned placed = 0, count[max_owners]{};
        std::vector<bool> used(server.nshards());
        for (unsigned i = 0; placed < owners * 4 && i < 4096; ++i) {
            auto key = "mix-" + std::to_string(i);
            const auto sid = server.router().shard_of(FlatStore::hash_key(Slice(key)));
            const auto owner = server.worker_of_shard(sid);
            if (used[sid] || count[owner] == 4) continue;
            used[sid] = true;
            const unsigned n = count[owner]++;
            keys[n % 2][owner + owners * (n / 2)] =
                "$" + std::to_string(key.size()) + "\r\n" + key + "\r\n";
            ++placed;
        }
        require(placed == 4 * owners, "distinct read and write shards on every owner");

        std::string missing = "*" + std::to_string(width) + "\r\n";
        for (unsigned i = 0; i < width; ++i) missing += "$-1\r\n";
        unsigned gets = 0, sets = 0, waits = 0, visits = 0;
        unsigned first = 0, owner_visits = 0, tasks = 0;
        const unsigned pair_at = (2 * pipe + 2) % 20;
        std::string pattern;
        unsigned expected_visits = 0, expected_owners = 0;
        for (unsigned p = 0; p < 5; ++p) {
            Client c(-1);
            c.set_id(width * 100 + p);
            record_writes(c);
            c.set_ifid_thread(0);
            c.set_wb_slot(io.self_->assign_wb_slot(&c));
            std::string wire;
            for (unsigned i = 0; i < pipe; ++i) {
                const unsigned j = p * pipe + i + 20 - pair_at;
                const bool set = writes || (reads ? j % 20 < 2 : i % 4 >= 2);
                wire += "*" + std::to_string(1 + width * (set ? 2 : 1));
                wire += set ? "\r\n$4\r\nMSET\r\n" : "\r\n$4\r\nMGET\r\n";
                for (unsigned k = 0; k < width; ++k) {
                    wire += keys[set][width == 8 ? 8 * (i % 2) + k : k];
                    if (set) wire += "$1\r\nv\r\n";
                }
            }
            size_t available;
            char* dst = c.read_space(wire.size(), available, true);
            require(dst && available >= wire.size(), "whole receive fits");
            std::memcpy(dst, wire.data(), wire.size());
            for (unsigned turn = 0; turn < pipe && c.rob().dispatch_id() < pipe; ++turn) {
                auto& rob = c.rob();
                const auto begin = rob.dispatch_id();
                if (!turn) {
                    if (server.cfg().reorder) io.r7_on_recv<false, false, true>(&c, wire.size());
                    else io.on_recv<false, false, true>(&c, wire.size());
                    visit(c);
                } else if (c.capacity_wait()) retry();
                else visit(c);
                ++visits;
                waits += c.capacity_wait();
                const auto end = rob.dispatch_id();
                // The owner can hold a read without fencing the parser. Read and write keys are
                // disjoint here, but the next write to the same keys waits for the earlier group.
                unsigned used = 0;
                uint64_t lanes = 0, written = 0;
                for (unsigned i = begin; i < pipe; ++i) {
                    const auto j = p * pipe + i + 20 - pair_at;
                    const bool set = writes || (reads ? j % 20 < 2 : i % 4 >= 2);
                    const unsigned fanout = std::min(width, owners);
                    const auto owners_here = ((1ull << fanout) - 1) << (width == 8 ? width * (i % 2) : 0);
                    if (set && (written & owners_here)) break;
                    if (set) written |= owners_here;
                    ++used;
                    lanes |= owners_here;
                }
                require(end == begin + used, "exact prefix before a repeated write");
                ++expected_visits;
                expected_owners += std::popcount(lanes);
                if (p == 2 && !turn) first = end;
                pattern += (turn ? "," : "/") + std::to_string(end - begin);
                require(end > begin || c.capacity_wait(), "each visit advances or waits for room");
                for (auto id = begin; id < end; ++id) {
                    const auto& op = rob.at(id);
                    require(op.wb_group_valid && wblat::group_end(op, id) == end,
                            "one group covers the published prefix");
                    if (op.cmd_name().eq_icase("mget")) ++gets;
                    else if (op.cmd_name().eq_icase("mset")) ++sets;
                    else require(false, "unexpected command class");
                }
                for (unsigned i = 0; i < owners; ++i) {
                    const auto n = server.thread(i).notified_task_depth_capped(64);
                    tasks += n;
                    owner_visits += n != 0;
                }
                retire(c, &missing);
                io.scatter_pool_.refresh_snapshot_floor(server, 0);
            }
            require(c.rob().flush_id() == pipe && !c.capacity_wait(),
                    "retire each pipeline exactly once");
            finish(c);
        }
        server.atomic_retire_group(1, peer);
        const auto ngroups = wb->counters[wblat::Groups] - groups;
        const auto ncuts = server.atomic_snapshot_completions(0) - cuts;
        const auto nwrites = io.self_->atomic_groups() - admits;
        const auto nrefused = server.atomic_cut_window_refusals() - refused;
        std::printf("mix=%s p=%u k=%u db0=%d ro=%d owners=%u reads=%u cuts=%llu refused=%llu "
                    "writes=%u credits=%llu waits=%u first=%u visits=%u groups=%llu "
                    "posted=%u nonempty=%u prefixes=%s\n", name, pipe, width, kSingleDatabase,
                    server.cfg().reorder, owners, gets, (unsigned long long)ncuts,
                    (unsigned long long)nrefused, sets, (unsigned long long)nwrites,
                    waits, first, visits, (unsigned long long)ngroups, tasks, owner_visits, pattern.c_str());
        require(server.atomic_window_stalls() == stalls && !server.io_capacity_waits(),
                "no refusal from another worker's full share");
        // One task goes to each owner, including when two shards in the request belong to it.
        require(gets + sets == 5 * pipe && gets == (reads ? 9 : writes ? 0 : 1) * sets &&
                    ncuts == gets && nwrites == sets && tasks == std::min(width, owners) * (gets + sets) &&
                    server.atomic_read_floor() == UINT64_MAX, "class counts, owner tasks and cuts");
#if TOMO_STRICT_BUILD
        const unsigned refusals = server.cfg().reorder || pipe == 8 ? 0 : reads ? 15 : 5;
#else
        const unsigned refusals = 0;
#endif
        require(nrefused == refusals, "cut window refusal count");
        require(!waits && ngroups == expected_visits && visits == expected_visits &&
                owner_visits == expected_owners, "group count, parser visits and owner work");
    }
#endif
#ifdef TOMO_MSET_REPLAY
#include "multikey_batch_checks.inc"
#endif
    static void run(bool reorder) {
#ifdef TOMO_MSET_EMBED
        for (auto shape : {Mix::Reads, Mix::Balanced, Mix::Writes})
            for (unsigned pipe : {8u, 32u}) {
                    if (shape == Mix::Writes && pipe != 8) continue;
                    CoreConcurrencyTest test(reorder, shape == Mix::Writes);
                    wblat::Binding binding(test.wb);
                    test.mix(shape, pipe, 8);
                    if (shape == Mix::Balanced) test.mix(shape, pipe, 32);
                }
#endif
#if !TOMO_STRICT_BUILD
        {
            CoreConcurrencyTest test(reorder, false);
            wblat::Binding binding(test.wb);
            test.one_inbox_slot();
            test.queue_cleanup();
        }
#endif
        CoreConcurrencyTest test(reorder);
        wblat::Binding binding(test.wb);
        test.grouping();
        test.sustained();
        test.pending_exec();
        test.barrier();
        test.forced_group();
    }
};
}  // namespace tomo

int main(int argc, char** argv) {
    tomo::g_ring_epoll_mode = true;  // eventfd mailboxes only, no kernel receives or sends
    const bool armed = argc == 2 && !std::strcmp(argv[1], "armed");
    tomo::CoreConcurrencyTest::require((argc == 1 || armed) &&
        tomo::command_registry_init(false, true, armed), "command registry");
    // S2 learns costs at the owner. Arming selects the hash wrappers,
    // while both registries must route MSET to the same scatter handler.
    const auto* mset = tomo::command_lookup(tomo::Slice("MSET"));
    const auto* hget = tomo::command_lookup(tomo::Slice("HGET"));
    constexpr auto route = tomo::CmdFlags::MultiShard | tomo::CmdFlags::Write;
    tomo::CoreConcurrencyTest::require(mset && (mset->flags & route) == route &&
        mset->handler == tomo::cmd_xshard_only && mset->first_key == 1 && mset->key_step == 2 &&
        hget && bool(hget->flags & tomo::CmdFlags::ReadLocalHash) == armed,
        "MSET scatter route and selected read-local registry");
#ifdef TOMO_MSET_REPLAY
    tomo::CoreConcurrencyTest::batch_checks();
#else
    for (bool reorder : {true, false}) tomo::CoreConcurrencyTest::run(reorder);
#endif
    std::puts("PASS mset batch");
}
