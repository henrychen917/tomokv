// Real ThreadCtx inboxes and executor dispatch, virtual time, no server/ports/rings/workers.
#include "src/core/io_loop.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sched.h>
#include <string>
#include <thread>
#include <vector>

// Interpose for real executor turns. Queue tests count samples directly
// through the drain's clock parameter.
static thread_local const uint64_t* virtual_ns = nullptr;
extern "C" int __real_clock_gettime(clockid_t, timespec*);
extern "C" int __wrap_clock_gettime(clockid_t id, timespec* ts) {
    if (id != CLOCK_MONOTONIC || !virtual_ns) return __real_clock_gettime(id, ts);
    ts->tv_sec = *virtual_ns / 1'000'000'000;
    ts->tv_nsec = *virtual_ns % 1'000'000'000;
    return 0;
}

namespace tomo {
struct FusedDrainTest {
    static_assert(sizeof(Config) == 624 && sizeof(ThreadCtx) == 1408);
    static_assert(kFusedDrainBudgetUs == 1000 && kGenthreadExBatchOps == 32);
    static_assert(kLongYieldQuantumNs == 50'000);
    static constexpr uint64_t limit_ns = kFusedDrainBudgetUs * 1000ULL;

    static void check(bool ok, const char* why) {
        if (!ok) { std::fprintf(stderr, "FAIL fused drain: %s\n", why); std::exit(1); }
    }
    template <bool Private = false>
    static void post(ThreadCtx& ctx, unsigned p, unsigned id, bool notify = false) {
        Ring ring;
        const Task task{nullptr, id, int32_t(p), nullptr};
        if constexpr (Private) check(ctx.post_iofused_task_quiet(p, task, ctx.sig()), "private post");
        else check(ctx.post_task_quiet(p, task, ctx.sig()), "post task");
        if (notify) ctx.flush_task_notify(p, ring, ctx.sig());
    }
    static void init(ThreadCtx& ctx, unsigned producers) {
#if TOMO_SPLIT_BUILD
        ctx.init(0, Role::Ifid, producers, 0, 0);
#else
        ctx.init(0, Role::Ifid, producers, 0);
#endif
        check(ctx.init_task_inbox_local_fused(), "fused inbox");
    }
    // The original ExLoop take callback over the two unbounded ThreadCtx walks.
    template <bool Private, class Execute>
    static unsigned unbounded(ThreadCtx& ctx, bool unmasked, Execute&& exec) {
        Task batch[kGenthreadExBatchOps];
        unsigned held = 0;
        auto take = [&](const Task& task) {
            batch[held++] = task;
            if (held == kGenthreadExBatchOps) {
                exec(batch, held);
                held = 0;
            }
        };
        const auto n = unmasked ? ctx.drain_tasks_unmasked<Private>(take)
                                : ctx.drain_tasks<Private>(take);
        if (held) exec(batch, held);
        return n;
    }
    template <bool Private>
    static void ordinary_order(bool unmasked) {
        auto trace = [&](bool bounded) {
            ThreadCtx ctx;
            init(ctx, 128);
            if constexpr (!Private) {
                std::vector<uint32_t> io;
                for (unsigned p = 0; p < 128; ++p) if (p != 126) io.push_back(p);
                check(ctx.remask_task_inbox_quiesced(io, {126}), "shared inbox");
            }
            unsigned sent = 0;
            auto add = [&](unsigned p, unsigned count, bool flag = true) {
                while (count--) post<Private>(ctx, p, ++sent, flag && !count);
            };
            add(127, 2);
            add(64, 20);
            add(63, 6);
            add(6, 1, false);
            add(2, 31);
            add(0, 9);
            FusedDrainBudget budget;
            uint64_t now = 0;
            std::vector<std::vector<uint64_t>> batches;
            auto execute = [&](const Task* batch, unsigned n) {
                auto& ids = batches.emplace_back();
                for (unsigned i = 0; i < n; ++i)
                    ids.push_back((uint64_t(batch[i].shard) << 32) | batch[i].op_id);
                if (batches.size() == 1) {
                    check(n == 32 && batch[31].shard == 2, "cross-lane first batch");
                    check(bool(ctx.task_notify_.peek(1)) == !unmasked, "later word capture timing");
                    add(0, 1);    // visited, must wait for another pass
                    add(2, 1);    // refill the active producer
                    add(65, 1);   // first publication in a later word
                }
                now += n * 1000;
            };
            auto drain = [&](bool audit) {
                return bounded ? ctx.drain_tasks_budgeted<Private>(budget, execute, audit, [&] { return now; })
                               : unbounded<Private>(ctx, audit, execute);
            };
            const auto n = drain(unmasked);
            check(n == (unmasked ? 71u : 70u) && batches.size() == 3 &&
                  batches[1].size() == 32 && batches[2].size() == n - 64, "two batches and a tail");
            check(ctx.task_notify_.peek(0) == 5 && ctx.task_notify_.peek(1) == (unmasked ? 2u : 0u),
                  "only publications after the word take survive");
            check(drain(true) == sent - n && ctx.task_in_->all_quiesced() && !ctx.any_ex_inbound(),
                  "second sweep retires exactly the skipped work");
            if (bounded) check(!budget.hits && !budget.capped_batches && budget.batches == 4,
                               "ordinary calls never cut short");
            return batches;
        };
        check(trace(true) == trace(false), "task identities, order and batches match unbounded drain");
    }
    static bool contenders_ready(ThreadCtx& owner) {
        return owner.task_in_->depth(0) && owner.task_in_->depth(1) &&
               (owner.task_notify_.peek(0) & 3) == 3;
    }
    template <bool Private>
    static void slow_tail(bool unmasked, uint64_t duration) {
        ThreadCtx ctx;
        init(ctx, 8);
        FusedDrainBudget budget;
        uint64_t now = 0;
        post<Private>(ctx, 7, 0, !unmasked);
        auto clock = [&] { return now; };
        check(ctx.drain_tasks_budgeted<Private>(budget, [&](const Task* batch, unsigned n) {
            check(n == 1 && !batch[0].op_id && ctx.task_in_->all_quiesced(), "retired SORT tail");
            // As in the one-wave schedules, the higher-numbered producer posts first.
            post<Private>(ctx, 1, 3, true);
            post<Private>(ctx, 0, 1, true);
            post<Private>(ctx, 0, 2, true);
            now += duration;
        }, unmasked, clock) == 1, "busy owner finished its scan");
        check(budget.hits == (duration >= limit_ns) && budget.max_us == (duration + 999) / 1000,
              "a completed tail can still hit the deadline");
        check(ctx.drain_tasks_budgeted<Private>(budget, [&](const Task* batch, unsigned n) {
            check(n == 3, "fresh scan after a slow tail keeps one batch");
            for (unsigned i = 0; i < n; ++i) check(batch[i].op_id == i + 1, "producer zero before one");
        }, false, clock) == 3 && budget.batches == 2 && !budget.capped_batches &&
              ctx.task_in_->all_quiesced(), "all contenders dispatched together");
    }
    template <bool Private>
    static void fifo_rotation(bool unmasked) {
        ThreadCtx ctx;
        init(ctx, 128);
        const unsigned lanes[]{0, 63, 64, 127};
        unsigned done[128]{}, sent[128]{};
        uint64_t time = 0, expected_left = 0;
        for (auto p : lanes) {
            const unsigned count = p == 0 ? 35 : 3;
            for (unsigned i = 0; i < count; ++i) post(ctx, p, sent[p]++, !unmasked);
            expected_left += count;
        }
        FusedDrainBudget budget;
        // One full slow batch on producer zero, then four singleton turns per lane.
        for (unsigned turn = 0; turn < 17; ++turn) {
            const unsigned wanted = lanes[turn % 4];
            const unsigned size = turn ? 1 : 32;
            const uint64_t start = time;
            unsigned calls = 0;
            const auto count = ctx.drain_tasks_budgeted<Private>(budget, [&](const Task* batch, unsigned n) {
                check(n == size, "adaptation carries across calls");
                for (unsigned i = 0; i < n; ++i) {
                    check(unsigned(batch[i].shard) == wanted, "rotation crosses both words and wraps");
                    check(batch[i].op_id == done[wanted]++, "producer FIFO across bounded calls");
                }
                check(!ctx.task_in_->quiesced(wanted), "full batch precedes last retirement");
                expected_left -= n;
                // Quiet refill in the active drain. No publication repairs the suffix for us.
                if (sent[wanted] < (wanted == 0 ? 36u : 4u)) {
                    post(ctx, wanted, sent[wanted]++);
                    ++expected_left;
                }
                time += 2'000'000 * n;
                ++calls;
            }, unmasked && turn == 0, [&] { return time; });
            check(count == size && calls == 1, "deadline stops after one slow batch");
            check(time - start == 2'000'000 * size && budget.max_us == 64'000, "virtual maximum");
            check(budget.hits == turn + 1, "one hit per budget exit");
            check(budget.batches == turn + 1 && budget.capped_batches == turn, "cap in force at dispatch");
            check(ctx.notified_task_depth_capped(UINT32_MAX) == expected_left,
                  "all retained producers reflagged without a new producer notification");
        }
        check(!expected_left && ctx.task_in_->all_quiesced(), "every received task retired exactly once");
        check(ctx.drain_tasks_budgeted<Private>(budget, [](const Task*, unsigned) {
            check(false, "duplicate task");
        }, false, [&] { return time; }) == 0,
              "only harmless empty flags remain");
        check(!ctx.any_ex_inbound(), "empty suffix flags clear");
    }
    template <bool Private>
    static void races_and_deadlines() {
        ThreadCtx ctx;
        init(ctx, 128);
        FusedDrainBudget budget;
        budget.batch_cap = 1;
        budget.next_producer = 127;
        post(ctx, 127, 1, true);
        post(ctx, 64, 2, true);
        uint64_t time = 0;
        check(ctx.drain_tasks_budgeted<Private>(budget, [&](const Task* batch, unsigned n) {
            check(n == 1 && batch[0].op_id == 1, "start cursor honored");
            // Publish after capture. Neither empty flag can be reconstructed from depth.
            post(ctx, 0, 3, true);
            ctx.task_notify_.publish(5);
            ctx.task_notify_.publish(66);
            time += limit_ns;
        }, false, [&] { return time; }) == 1, "stop exactly at deadline");
        check(ctx.notified_task_depth_capped(3) == 2,
              "racing earlier word and captured later word both survive");
        check((ctx.task_notify_.peek(0) & 32) && (ctx.task_notify_.peek(1) & 4),
              "repair preserves concurrent notifications in both words");
        unsigned seen = 0;
        check(ctx.drain_tasks_budgeted<Private>(budget, [&](const Task* batch, unsigned n) {
            check(n == 1 && batch[0].op_id == 3 - seen++, "resume after producer 127 across words");
        }, false, [&] { return time; }) == 2, "next masked call finds both tasks");
        check(seen == 2 && budget.next_producer == 0 && budget.batch_cap == 32,
              "complete drain restores ordinary batching");
        post(ctx, 0, 4, true);
        const auto old_hits = budget.hits.load();
        check(ctx.drain_tasks_budgeted<Private>(budget, [](const Task*, unsigned) {
            check(false, "task starts after deadline");
        }, false, [&] { const auto value = time; time += limit_ns; return value; }) == 0,
              "setup time counts before the first batch");
        check(budget.hits == old_hits + 1 && budget.batches == 3 && budget.next_producer == 1 &&
              budget.batch_cap == 32 && ctx.notified_task_depth_capped(1) == 1,
              "zero-task budget exit retains the work");
        check(ctx.drain_tasks_budgeted<Private>(budget, [](const Task* batch, unsigned n) {
            check(n == 1 && batch[0].op_id == 4, "last task");
        }, false, [&] { return time; }) == 1, "masked drain recovers setup suffix");
        check(!budget.next_producer, "completion clears the resume cursor");
    }
    template <bool Private>
    static void full_rotation_deadline() {
        ThreadCtx ctx;
        init(ctx, 2);
        FusedDrainBudget budget;
        for (unsigned i = 0; i < 31; ++i) post(ctx, 0, i, true);
        post(ctx, 1, 31, true);
        post(ctx, 1, 32, true);
        uint64_t time = 0;
        check(ctx.drain_tasks_budgeted<Private>(budget, [&](const Task* batch, unsigned n) {
            check(n == 32 && batch[0].op_id == 0 && batch[31].op_id == 31, "full cross-producer batch");
            check(ctx.task_in_->quiesced(0) && !ctx.task_in_->quiesced(1), "last retire still owed");
            post(ctx, 0, 33);
            time += 2 * limit_ns;
        }, false, [&] { return time; }) == 32, "full producer ring reaches deadline with a suffix");
        check(budget.hits == 1 && ctx.notified_task_depth_capped(3) == 2 && budget.next_producer == 1,
              "interruption at a complete wrap still rotates the next starting producer");
        check(budget.batch_cap == 1 && !budget.capped_batches, "slow batch reduces the resume cap");
        check(ctx.drain_tasks_budgeted<Private>(budget, [&](const Task* batch, unsigned n) {
            check(n == 1 && batch[0].op_id == 32, "producer one gets the first turn after a complete wrap");
            time += limit_ns;
        }, false, [&] { return time; }) == 1, "one-task next turn");
        check(ctx.drain_tasks_budgeted<Private>(budget, [](const Task* batch, unsigned n) {
            check(n == 1 && batch[0].op_id == 33, "remaining producer zero");
        }, false, [&] { return time; }) == 1, "complete-wrap suffix remains notified");
    }
    template <bool Private>
    static void adaptation(bool unmasked) {
        ThreadCtx ctx;
        init(ctx, 128);
        FusedDrainBudget budget;
        budget.next_producer = 100;
        // Fill across the high part of word 1, word 0 and the low part of word 1.
        // One nanosecond either side of the threshold catches integer mean rounding.
        constexpr unsigned sizes[]{32, 1, 1, 2, 4, 8, 16, 32, 32, 3};
        constexpr uint64_t durations[]{1'600'001, 50'000, 49'999, 99'999, 0, 0, 0, 0, 0, 150'001};
        unsigned posted = 0;
        for (unsigned size : sizes) posted += size;
        for (unsigned i = 0; i < posted; ++i)
            post(ctx, i < 9 ? 110 : i < 17 ? 127 : i < 28 ? 1 : 65, i, !unmasked);
        uint64_t time = 0;
        unsigned calls = 0, done = 0, samples = 0;
        auto clock = [&] { ++samples; return time; };
        auto run = [&](const Task* batch, unsigned n) {
            check(calls < std::size(sizes) && n == sizes[calls], "drop, hold on equality, double to 32");
            for (unsigned i = 0; i < n; ++i) check(batch[i].op_id == done++, "wrapped batch order");
            time += durations[calls++];
        };
        check(ctx.drain_tasks_budgeted<Private>(budget, run, unmasked, clock) == 32 &&
              budget.batch_cap == 1 && budget.next_producer == 66 && budget.hits == 1,
              "first batch averages just above threshold and stops on producer 65");
        check(samples == 4, "entry, setup, batch and deadline repair samples");
        samples = 0;
        check(ctx.drain_tasks_budgeted<Private>(budget, run, false, clock) == posted - 32,
              "fast recovery drains the suffix");
        check(done == posted && calls == std::size(sizes) && ctx.task_in_->all_quiesced(), "all batches ran");
        check(samples == 2 + (calls - 1), "entry, setup and one clock per batch including the tail");
        check(budget.hits == 1 && !budget.next_producer, "complete scan clears the cursor");
        check(budget.batches == calls && budget.capped_batches == 6, "only batches with a reduced cap count");
        check(budget.batch_cap == 32, "slow tail cannot shrink a fresh batch");
        check(ctx.drain_tasks_budgeted<Private>(budget, [](const Task*, unsigned) {
            check(false, "empty drain dispatched work");
        }, unmasked, clock) == 0, "empty drain");
        check(budget.batch_cap == 32 && budget.batches == calls && !budget.next_producer,
              "idle calls neither train nor rotate");
    }
    template <bool Private>
    static void overshoot(bool unmasked) {
        ThreadCtx ctx;
        init(ctx, 8);
        FusedDrainBudget budget;
        for (unsigned i = 0; i < 66; ++i) post(ctx, 3, i, !unmasked);
        uint64_t time = 0;
        unsigned done = 0, samples = 0;
        auto clock = [&] { ++samples; return time; };
        auto run = [&](const Task* batch, unsigned n) {
            check(n == (done < 64 ? 32 : 1), "no speculative extra batch after the deadline");
            // Open the last batch just 1 ns before the deadline, then spend 2 ms per task.
            time += done == 0 ? limit_ns - 1 : n * 2'000'000;
            for (unsigned i = 0; i < n; ++i) check(batch[i].op_id == done++, "overshoot FIFO");
        };
        check(ctx.drain_tasks_budgeted<Private>(budget, run, unmasked, clock) == 64, "two batches only");
        check(time - limit_ns == 32 * 2'000'000 - 1 && budget.max_us == 65'000,
              "overshoot approaches one full batch and maximum rounds up");
        check(samples == 5 && budget.hits == 1 && budget.batch_cap == 1 &&
              ctx.notified_task_depth_capped(3) == 2,
              "two boundaries, entry/setup/repair samples and no extra receives");
        const auto before = time;
        check(ctx.drain_tasks_budgeted<Private>(budget, run, false, clock) == 1 &&
              time - before == 2'000'000 && ctx.notified_task_depth_capped(2) == 1, "one slow task on the next turn");
        check(ctx.drain_tasks_budgeted<Private>(budget, run, false, clock) == 1 &&
              budget.hits == 3 && budget.capped_batches == 2 && ctx.task_in_->all_quiesced(),
              "slow stream stays at cap one to the end");
    }

    // Finish a cross-lane batch after an earlier producer has gone quiet. Neither
    // that lane nor a never-flagged lane will be in the captured suffix.
    template <bool Private>
    static void quiet_refill(bool unmasked) {
        ThreadCtx ctx;
        init(ctx, 66);
        FusedDrainBudget budget;
        post(ctx, 0, 0, !unmasked);
        for (unsigned i = 1; i < 32; ++i) post(ctx, 64, i, !unmasked);
        uint64_t time = 0;
        auto clock = [&] { return time; };
        check(ctx.drain_tasks_budgeted<Private>(budget, [&](const Task* batch, unsigned n) {
            check(n == 32 && ctx.task_in_->quiesced(0) && !ctx.task_in_->quiesced(64),
                  "all but the last item have retired at full dispatch");
            for (unsigned i = 0; i < n; ++i) check(batch[i].op_id == i, "cross-word FIFO");
            post(ctx, 0, 33);
            post(ctx, 65, 32);
            time += limit_ns;
        }, unmasked, clock) == 32, "exact deadline with two quiet arrivals");
        check(budget.next_producer == 65 && ctx.notified_task_depth_capped(3) == 2,
              "repair includes quiet refills outside the suffix");
        check(ctx.drain_tasks_budgeted<Private>(budget, [](const Task* batch, unsigned n) {
            check(n == 2 && batch[0].op_id == 32 && batch[1].op_id == 33,
                  "next sweep serves producer 65 before zero");
        }, false, clock) == 2 && ctx.task_in_->all_quiesced(), "all quiet arrivals retired");
    }

    struct Fixture {
        std::unique_ptr<Server> server{std::make_unique<Server>()};
        ExLoopT<true> loop;
        std::vector<std::unique_ptr<Client>> clients;
        uint64_t time = 0, task_ns = 2'000'000;
        unsigned completed = 0, first_depth = 0;
        explicit Fixture(ThreadMode mode = ThreadMode::Fused, int atomic = -1) {
            cpu_set_t cpus;
            CPU_ZERO(&cpus);
            check(sched_getaffinity(0, sizeof(cpus), &cpus) == 0, "test affinity");
            std::string domain;
            unsigned count = 0;
            for (int cpu = 0; cpu < CPU_SETSIZE && count < 8; ++cpu) {
                if (!CPU_ISSET(cpu, &cpus)) continue;
                if (count++) domain += '+';
                domain += std::to_string(cpu);
            }
            check(count == 8 && server->topo_.declare(domain.c_str()), "eight allowed fixture CPUs");
            check(mode == ThreadMode::Fused ? server->placement_.build_fused(server->topo_, nullptr)
                                           : server->placement_.build_even(server->topo_, 6, 2), "placement");
            check(server->placement_.reserve_runtime_roles(8), "roles");
            Config cfg;
            if constexpr (kSplitBuild) cfg.thread_mode = mode;
            cfg.shards = 16;
            if (atomic >= 0) {
                cfg.wb_policy = 1;  // Script execution has no submission ring in this fixture.
                cfg.key_lb = cfg.client_lb = cfg.flip_auto = 0;
                cfg.atomic = atomic;
            }
            if constexpr (kSingleDatabase) cfg.databases = 1;
            if constexpr (kStrictBuild) cfg.strict_order = 1;
            check(cfg.thread_mode == mode && !cfg.read_local && !cfg.reorder, "ordinary release path");
            check(server->init(cfg), "in-memory initialization");
            loop.srv_ = server.get();
            loop.self_ = &server->thread(0);
            check(loop.self_->init_task_inbox_local_fused(), "executor inbox");
            loop.cached_now_ms_ = 1000;
            loop.refresh_live_config();
            loop.bind_fused_completion(this, [](void* context, Client*) {
                auto& f = *static_cast<Fixture*>(context);
                if (!f.completed) f.first_depth = f.loop.self_->task_in_->depth(0);
                ++f.completed;
                f.time += f.task_ns;
            });
            command_bind_server(server.get());
            command_set_local_context(nullptr, loop.self_);
        }
        ~Fixture() {
            command_set_local_context(nullptr, nullptr);
            command_bind_server(nullptr);
        }
        template <bool Private = false>
        uint32_t drain(bool unmasked) {
            virtual_ns = &time;
            const uint32_t n = loop.drain_tasks<kGenthreadExBatchOps, Private>(unmasked);
            virtual_ns = nullptr;
            return n;
        }
        void fill(unsigned count) {
            const int32_t sid = loop.self_->shards().front()->id();
            for (unsigned i = 0; i < count; ++i) {
                auto c = std::make_unique<Client>(-1);
                c->set_id(i + 1);
                c->set_ifid_thread(0);
                c->set_wb_slot(loop.self_->assign_wb_slot(c.get()));
                Op* op = c->rob().acquire<false>();
                check(op && op->push_arg(Slice("GET")) && op->push_arg(Slice("absent")), "GET arguments");
                op->spec = command_lookup(Slice("GET"));
                op->shard = sid;
                op->hash = FlatStore::hash_key(op->arg(1));
                op->state.store(OpState::Issued);
                c->rob().publish();
                check(loop.self_->post_task_quiet(0, {c.get(), 0, sid, nullptr}, loop.self_->sig()), "GET post");
                clients.push_back(std::move(c));
            }
            loop.self_->flush_task_notify(0, loop.ring_, loop.self_->sig());
        }
        void retire() {
            for (auto& c : clients) {
                check(c->rob().drain([](Op& op) {
                    check(std::string(op.reply.data(), op.reply.size()) == "$-1\r\n", "GET reply unchanged");
                }) == 1, "one completed reply");
                check(c->rob().quiesced(), "ROB retired");
            }
        }
        void info(uint64_t hits, uint64_t longest, uint64_t batches, uint64_t capped) {
            Op op;
            check(op.push_arg(Slice("INFO")) && op.push_arg(Slice("STATS")), "INFO arguments");
            command_lookup(Slice("INFO"))->handler(server->shard(0), op);
            const std::string body(op.reply.data(), op.reply.size());
            auto field = [&](const char* name, uint64_t value) {
                const std::string row = std::string("\r\nfused_drain_") + name + ":" +
                                        std::to_string(value) + "\r\n";
                check(body.find(row) != std::string::npos, name);
            };
            field("budget_hits", hits);
            field("max_us", longest);
            field("batches", batches);
            field("capped_batches", capped);
            unsigned count = 0;
            for (size_t pos = 0; (pos = body.find("\r\nfused_drain_", pos)) != std::string::npos; ++pos)
                ++count;
            check(count == 4, "exactly four aggregate INFO fields");
        }
    };

    static void release_defaults() {
        Fixture f;
        Op get;
        check(get.push_arg(Slice("CONFIG")) && get.push_arg(Slice("GET")) &&
              get.push_arg(Slice("fused-drain-budget-us")), "CONFIG GET arguments");
        command_lookup(Slice("CONFIG"))->handler(f.server->shard(0), get);
        check(std::string(get.reply.data(), get.reply.size()) == "*0\r\n", "no drain setting");

        // Use the normal production entry with no budget state supplied by the test.
        // Exactly 1 ms of cheap work must stop the drain even though its cap stays 32.
        f.info(0, 0, 0, 0);
        f.fill(33);
        f.task_ns = 31'250;
        check(f.drain(false) == 32 && f.completed == 32 && f.first_depth == 1,
              "release defaults bound a busy producer at 1000 us");
        f.info(1, 1000, 1, 0);
        check(f.drain(false) == 1 && f.completed == 33, "release defaults retain the suffix");
        f.info(1, 1000, 2, 0);
        f.retire();
    }

    static void shard_drain() {
        Fixture f;
        auto& s = *f.server;
        f.loop.lb_controller_armed_ = true;
        f.fill(33);
        f.task_ns = limit_ns / 32;
        s.lb_coordinator_ = 1;
        s.lb_start_shard_drain();
        for (auto tid : s.placement().ifid_threads()) s.lb_ack(tid);
        check(s.lb_begin_ex_drain(), "all producers acknowledged before the shard drain");

        // ExDrain polls unmasked. Its first pass hits the ordinary deadline
        // with an old-route task still in the inbox, so the owner must wait.
        check(f.drain(true) == 32 && s.fused_drain_budget(0).hits == 1,
              "unmasked shard drain stopped at the first deadline");
        check(!f.loop.lb_control_pass() && !s.lb_acked(0),
              "no executor acknowledgement with an old-route suffix");
        check(f.drain(true) == 1 && f.completed == 33, "next shard drain completes the suffix");
        check(f.loop.lb_control_pass() && s.lb_acked(0),
              "executor acknowledges after the last old-route task");
        f.retire();
    }

    template <bool Private>
    static void executor(bool unmasked) {
        {
            Fixture f;
            f.fill(65);
            check(f.drain<Private>(unmasked) == 32 && f.completed == 32 && f.first_depth == 33,
                  "executor stops after one full slow batch");
            f.info(1, 64'000, 1, 0);
            check(f.drain<Private>(false) == 1, "next call stops after one two-ms task");
            f.info(2, 64'000, 2, 1);
            f.task_ns = 1000;
            check(f.drain<Private>(false) == 32, "executor finds reflagged suffix and recovers");
            check(f.loop.self_->sig().ops == 65 && f.completed == 65, "owner task accounting");
            // Caps 1, 2, 4, 8, 16, then a short tail at cap 32.
            f.info(2, 64'000, 8, 6);
            f.retire();

            auto& other = f.server->fused_drain_budget(7);
            check(other.batch_cap == 32 && !other.next_producer, "independent worker state");
            other.hits = 3;
            other.batches = 7;
            other.capped_batches = 2;
            other.max_us = 65'001;
            f.info(5, 65'001, 15, 8);
        }
        {
            Fixture f;
            f.task_ns = 1000;
            f.fill(65);
            check(f.drain<Private>(unmasked) == 65 && f.completed == 65 && f.first_depth == 33,
                  "ordinary traffic drains two full batches plus a tail");
            f.info(0, 65, 3, 0);
            f.retire();
        }
    }
    static void same_connection(bool unmasked) {
        Fixture f;
        f.fill(31);  // The first SET fills the slow batch. The GET must wait for the next turn.
        Client client(-1);
        client.set_id(99);
        client.set_ifid_thread(0);
        client.set_wb_slot(f.loop.self_->assign_wb_slot(&client));
        const int32_t sid = f.loop.self_->shards().front()->id();
        const std::initializer_list<Slice> commands[]{
            {Slice("SET"), Slice("ordered"), Slice("first")},
            {Slice("GET"), Slice("ordered")},
            {Slice("SET"), Slice("ordered"), Slice("second")},
            {Slice("GET"), Slice("ordered")}};
        for (const auto& args : commands) {
            Op* op = client.rob().acquire<false>();
            check(op != nullptr, "pipeline ROB slot");
            for (auto arg : args) check(op->push_arg(arg), "pipeline arguments");
            op->spec = command_lookup(op->arg(0));
            op->hash = FlatStore::hash_key(op->arg(1));
            op->shard = sid;
            op->state.store(OpState::Issued);
            const auto id = client.rob().dispatch_id();
            client.rob().publish();
            check(f.loop.self_->post_task_quiet(0, {&client, id, sid, nullptr}, f.loop.self_->sig()), "pipeline post");
        }
        f.loop.self_->flush_task_notify(0, f.loop.ring_, f.loop.self_->sig());
        const char* expected[]{"+OK\r\n", "$5\r\nfirst\r\n", "+OK\r\n", "$6\r\nsecond\r\n"};
        for (unsigned i = 0; i < 4; ++i) {
            check(f.drain(unmasked && i == 0) == (i ? 1u : 32u),
                  "one pipeline operation crosses the bound");
            check(client.rob().drain([&](Op& op) {
                std::string wire(op.reply.data(), op.reply.size());
                if (op.reply_code_) {
                    char buffer[64];
                    wire.append(buffer, format_reply_code(buffer, op.reply_code_, op.reply_ival_));
                }
                check(wire == expected[i], "read-your-own-writes across budget exits");
            }) == 1, "pipeline replies retire one at a time");
        }
        check(client.rob().quiesced() && f.server->fused_drain_budget(0).hits == 4, "pipeline completed across four hits");
        f.retire();
    }
    static void run() {
        check(command_registry_init(false), "command registry");
        release_defaults();
        shard_drain();
        for (bool unmasked : {false, true}) {
            ordinary_order<false>(unmasked);
            ordinary_order<true>(unmasked);
            for (auto duration : {limit_ns - 1, limit_ns, 380 * limit_ns}) {
                slow_tail<false>(unmasked, duration);
                slow_tail<true>(unmasked, duration);
            }
            fifo_rotation<false>(unmasked);
            fifo_rotation<true>(unmasked);
            adaptation<false>(unmasked);
            adaptation<true>(unmasked);
            overshoot<false>(unmasked);
            overshoot<true>(unmasked);
            executor<false>(unmasked);
            executor<true>(unmasked);
            quiet_refill<false>(unmasked);
            quiet_refill<true>(unmasked);
            same_connection(unmasked);
        }
        races_and_deadlines<false>();
        races_and_deadlines<true>();
        full_rotation_deadline<false>();
        full_rotation_deadline<true>();
#if TOMO_SPLIT_BUILD
        Fixture split(ThreadMode::Split);
        check(!split.server->fused_drain_budgets_, "no fused state in split placement");
        split.info(0, 0, 0, 0);
#endif
    }
};

#if !TOMO_STRICT_BUILD
// Reproduce the fused one-wave windows with real parsing, PLACE, writer
// refusal and EXEC. A virtual slow tail stands in for the blocking SORT.
struct CoreConcurrencyTest {
    enum Schedule { ParkSet, ParkMset, ThreeParty };
    static void onewave(Schedule schedule, unsigned other, bool atomic) {
        using Test = FusedDrainTest;
        auto check = Test::check;
        Test::Fixture f(ThreadMode::Fused, atomic);
        Server& server = *f.server;
        std::string error;
        check(acl_initialize(server, server.cfg(), error), "one-wave ACL");
        auto loops = std::make_unique<FusedExLoop[]>(8);
        auto ios = std::make_unique<IoLoop[]>(2);
        for (unsigned i = 0; i < 8; ++i) {
            auto& ex = loops[i];
            ex.srv_ = &server;
            ex.self_ = &server.thread(i);
            if (i) check(ex.self_->init_task_inbox_local_fused(), "owner inbox");
            ex.bind_fused_completion(nullptr, [](void*, Client*) {});
            ex.refresh_live_config();
            if (i < 2) {
                auto& io = ios[i];
                io.srv_ = &server;
                io.self_ = ex.self_;
                io.fused_executor_ = &ex;
                io.script_busy_global_ = server.script_busy_global_word();
                io.refresh_notify_config();
                io.cache_writeback_config();
            }
        }
        auto key = [&](unsigned tid, std::string prefix) {
            const int sid = server.thread(tid).shards().front()->id();
            for (unsigned i = 0; i < 4000; ++i) {
                auto k = prefix + std::to_string(i);
                if (server.router().shard_of(FlatStore::hash_key(Slice(k.data(), k.size()))) == sid)
                    return k;
            }
            check(false, "one-wave key placement");
            return std::string{};
        };
        const auto busy = key(7, "busy"), peer = key(other, "peer"), third = key(2, "third");
        const auto eb = key(schedule == ParkMset ? 2 : 7, "eb");
        const bool three = schedule == ThreeParty;
        const auto& a = three ? peer : busy;
        const auto& b = three ? busy : peer;
        Client x(-1), u(-1), w(-1);
        auto send = [&](Client& c, unsigned tid, unsigned id, const std::string& wire) {
            c.set_id(id);
            c.set_ifid_thread(tid);
            c.set_wb_slot(server.thread(tid).assign_wb_slot(&c));
            check(wire.size() <= c.rcap(), "one-wave request buffer");
            std::memcpy(c.rbuf(), wire.data(), wire.size());
            c.commit_read(wire.size());
            ios[tid].parse_entry<false, kGenthreadIfidBatchOps>(&c);
        };
        auto turn = [&](unsigned tid) {
            auto& loop = loops[tid];
            command_set_local_context(nullptr, loop.self_);
            loop.service_multi_retries();
            loop.service_atomic_deferred();
            loop.service_xshard_retries();
            if (loop.xshard_retries_.empty()) loop.service_ordered_deferred();
            if (loop.xshard_retries_.empty() && loop.ordered_deferred_.empty()) loop.drain_tasks();
            loop.flush_xshard_commits();
        };
        auto& owner = server.thread(7);
        auto& budget = server.fused_drain_budget(7);
        Test::post(owner, 7, 0, true);
        virtual_ns = &f.time;
        check(owner.drain_tasks_budgeted(budget, [&](const Task*, unsigned n) {
            check(n == 1, "one blocking tail");
            std::string first;
            if (schedule == ParkSet) first = "SET " + busy + " g\r\n";
            if (schedule == ParkMset) first = "MSET " + busy + " g " + third + " g\r\n";
            send(x, 1, 101, first + "MULTI\r\nSET " + peer + " x\r\nSET " +
                            (three ? busy : eb) + " x\r\nEXEC\r\n");
            turn(other);
            if (schedule == ParkMset) {
                turn(2);
                check(x.rpos() < x.rlen() && x.rob().in_flight(), "EXEC held behind MSET");
            }
            send(u, 0, 102, "EVAL \"redis.call('SET',KEYS[1],ARGV[1]) redis.call('SET',KEYS[2],ARGV[1]) "
                            "return ARGV[1]\" 2 " + a + " " + b + " u\r\n");
            turn(other);
            if (three) send(w, 0, 103, "SET " + busy + " w\r\n");
            f.time += 380 * Test::limit_ns;
        }, false, [&] { return f.time; }) == 1 && budget.hits == 1, "one-wave SORT deadline");
        check(server.script_claim_first_stat(0) == 1 && Test::contenders_ready(owner),
              "contenders posted behind SORT");
        const auto writers = server.txn_counter(TxnCounter::WriterWaits);
        const auto places = server.txn_counter(TxnCounter::PlaceWaits);
        turn(7);
        if (schedule != ParkMset)
            check(server.txn_counter(TxnCounter::WriterWaits) > writers ||
                  (three && server.txn_counter(TxnCounter::PlaceWaits) > places),
                  "one-wave claim actually refused work");
        check(budget.batches == 2 && !budget.capped_batches, "one contender batch");

        std::string replies[3];
        auto retire = [&](Client& c, unsigned index) {
            auto& io = ios[c.ifid_thread()];
            c.rob().drain([&](Op& op) {
                if (op.has_multi_state()) multi_retire_entry(io, c, op);
                else if (op.has_scatter_state())
                    xshard_retire(server, *io.self_, io.ring_, c, op, io.scatter_pool_, c.ifid_thread(),
                                  nullptr, nullptr, nullptr);
                auto& reply = replies[index];
                if (op.direct_len) reply.append(op.direct, op.direct_len);
                reply.append(op.reply.data(), op.reply.size());
                if (op.reply_code_) {
                    char buf[64];
                    reply.append(buf, format_reply_code(buf, op.reply_code_, op.reply_ival_));
                }
            });
            if (c.rob().quiesced()) c.barrier_release_quiesced();
            if (c.rpos() < c.rlen()) io.parse_entry<false, kGenthreadIfidBatchOps>(&c);
            return c.rob().quiesced() && c.rpos() == c.rlen();
        };
        bool done = false;
        for (unsigned pass = 0; pass < 256 && !done; ++pass) {
            for (unsigned i = 0; i < 2; ++i) multi_owner_pass_entry(ios[i]);
            for (unsigned i = 0; i < 8; ++i) turn(i);
            done = retire(x, 0);
            done &= retire(u, 1);
            if (three) done &= retire(w, 2);
        }
        virtual_ns = nullptr;
        check(done && !server.atomic_inflight(), "one-wave clients finish within bounded owner turns");
        check(replies[0] == std::string(three ? "" : "+OK\r\n") +
                            "+OK\r\n+QUEUED\r\n+QUEUED\r\n*2\r\n+OK\r\n+OK\r\n" &&
              replies[1] == "$1\r\nu\r\n" && (!three || replies[2] == "+OK\r\n"), "one-wave replies");
        for (unsigned i = 0; i < server.nshards(); ++i)
            server.shard(i).store().atomic_shutdown_release_records();
        for (unsigned i = 0; i < 2; ++i) ios[i].reap_atomic_deferred();
        for (Client* client : {&x, &u, &w}) {
            if (client == &w && !three) continue;
            auto& io = ios[client->ifid_thread()];
            io.active_.erase(client);
            io.self_->release_wb_slot(client->wb_slot());
        }
    }
    static void run() {
        for (bool atomic : {false, true}) {
            for (unsigned peer : {0u, 1u}) {
                // Each in-memory server needs a fresh thread-local Lua workbench.
                std::thread(onewave, ParkSet, peer, atomic).join();
                if (atomic) std::thread(onewave, ParkMset, peer, atomic).join();
                std::thread(onewave, ThreeParty, peer, atomic).join();
            }
        }
        std::puts("PASS fused one-wave: 10 park-set, park-mset and three-party schedules");
    }
};
#endif
}  // namespace tomo

int main() {
    tomo::FusedDrainTest::run();
#if !TOMO_STRICT_BUILD
    tomo::CoreConcurrencyTest::run();
#endif
    std::puts("PASS fused drain: FIFO, rotation, reflag/refill/race, adaptive batches, overshoot, RYOW, release defaults, INFO");
}
