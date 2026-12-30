// Real inboxes and executor dispatch with virtual time. The wake check uses eventfd mailboxes.
#include "src/core/io_loop.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <sched.h>
#include <string>
#include <thread>
#include <vector>

// Interpose for real executor turns. Queue tests count samples directly
// through the drain's clock parameter.
static thread_local const uint64_t* virtual_ns = nullptr;
static thread_local unsigned virtual_samples = 0;
static thread_local unsigned wall_samples = 0;  // readings of the wall clock while the virtual one runs
static thread_local std::function<void()> after_wall;
extern "C" int __real_clock_gettime(clockid_t, timespec*);
extern "C" int __wrap_clock_gettime(clockid_t id, timespec* ts) {
    if (id == CLOCK_REALTIME && virtual_ns) {
        ++wall_samples;
        const int result = __real_clock_gettime(id, ts);
        if (after_wall) {
            auto post = std::exchange(after_wall, {});
            post();
        }
        return result;
    }
    if (id != CLOCK_MONOTONIC || !virtual_ns) return __real_clock_gettime(id, ts);
    ++virtual_samples;
    ts->tv_sec = *virtual_ns / 1'000'000'000;
    ts->tv_nsec = *virtual_ns % 1'000'000'000;
    return 0;
}

namespace tomo {
struct FusedDrainTest {
    static_assert(sizeof(Config) == 624 && sizeof(ThreadCtx) == 1408);
    static_assert(kGenthreadExBatchOps == 32);
    // Virtual clock inputs only. All actual cuts use the frozen visit allowance.
    static constexpr uint64_t limit_ns = 1'000'000;
    static constexpr unsigned prefix = 320;
    static constexpr uint64_t cheap_ns = limit_ns / prefix;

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
        ctx.init(0, Role::Ifid, producers, 0);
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
                    check(bool(ctx.task_notify_.peek(1)) == (!bounded && !unmasked),
                          "freeze all words before dispatch");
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
            const unsigned original = 68 + unsigned(unmasked);
            check(n == original + (bounded ? 0 : 2) && batches.size() == 3 &&
                  batches[1].size() == 32 && batches[2].size() == n - 64, "two batches and a tail");
            check(ctx.task_notify_.peek(0) == 5 && ctx.task_notify_.peek(1) == (bounded || unmasked ? 2u : 0u),
                  "only publications after the word take survive");
            check(drain(true) == sent - n && ctx.task_in_->all_quiesced() && !ctx.any_ex_inbound(),
                  "second sweep retires exactly the skipped work");
            if (bounded) check(!budget.hits && !budget.capped_batches && budget.batches == 4,
                               "ordinary calls never cut short");
            return batches;
        };
        const auto frozen = trace(true);
        const auto old = trace(false);
        // Late posts change which batch carries an id. Check every id,
        // including the same-producer refill, in each producer's FIFO.
        auto lanes = [](const auto& batches) {
            std::array<std::vector<uint64_t>,128> ids;
            for (const auto& batch : batches)
                for (auto id : batch) ids[id >> 32].push_back(uint32_t(id));
            return ids;
        };
        check(lanes(frozen) == lanes(old), "all ids in producer order, no loss or duplication");
    }
    static bool contenders_ready(ThreadCtx& owner) {
        const auto* script = owner.task_in_->front(0);
        return script && xshard_drain_progress(*script) &&
               script->client->rob().at(script->op_id).cmd_name().eq_icase("eval") &&
               owner.task_in_->depth(1) &&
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
            check(n == 1 && !batch[0].op_id && !ctx.task_in_->all_quiesced(), "SORT still owed");
            // As in the one-wave schedules, the higher-numbered producer posts first.
            post<Private>(ctx, 1, 3, true);
            post<Private>(ctx, 0, 1, true);
            post<Private>(ctx, 0, 2, true);
            now += duration;
        }, unmasked, clock) == 1, "busy owner finished its scan");
        check(!budget.hits && budget.max_us == (duration + 999) / 1000,
              "an uncontested finite tail cannot replenish");
        check(ctx.drain_tasks_budgeted<Private>(budget, [&](const Task* batch, unsigned n) {
            check(n == 3, "fresh scan after a slow tail keeps one batch");
            for (unsigned i = 0; i < n; ++i) check(batch[i].op_id == i + 1, "producer zero before one");
        }, false, clock) == 3 && budget.batches == 2 && !budget.capped_batches &&
              ctx.task_in_->all_quiesced(), "all contenders dispatched together");
    }
    // The adaptive-cap and fixed deadline controls moved to round_unit.cc.
    // Keep a real inbox control for both producer implementations.
    struct Hooks {
        bool open() const { return true; }
        unsigned capture(unsigned n) const { return n; }
        bool single(const Task*) const { return false; }
        bool boundary() const { return false; }
        bool waiting(bool) const { return true; }
        bool cut() const { return true; }
        uint64_t reference() const { std::abort(); }
    };
    template<bool Private>
    static void interrupted(bool audit) {
        ThreadCtx ctx;
        init(ctx,128);
        FusedDrainBudget budget;
        budget.sweep->cost.seed(1, kGenthreadExBatchOps);
        uint64_t time = 0;
        auto clock = [&] { return time; };
        for (unsigned id = 0; id < 64; ++id) post<Private>(ctx,0,id,id==63);
        post<Private>(ctx,127,64,true);
        auto first = [&](const Task* tasks, unsigned n) {
            check(n == 32 && !ctx.task_in_->all_quiesced(), "full gather still outstanding");
            for (unsigned i=0; i<n; ++i) check(tasks[i].op_id == i,"low lane order");
            time += 64*kGenthreadExBatchOps;
            post<Private>(ctx,0,65,true);
        };
        check(ctx.drain_tasks_budgeted<Private>(budget,first,audit,clock,Hooks{}) == 32 &&
              budget.hits == 1 && budget.capped_batches == 1, "equality cuts once");
        check(ctx.drain_tasks_budgeted<Private>(budget,[](const Task* tasks,unsigned n) {
            check(n==1 && tasks[0].op_id==64, "high lane ahead of refills");
        },false,clock,Hooks{}) == 1, "resume the same sweep");
        unsigned seen = 32;
        check(ctx.drain_tasks_budgeted<Private>(budget,[&](const Task* tasks,unsigned n) {
            for (unsigned i=0;i<n;++i,++seen)
                check(tasks[i].op_id == (seen==64 ? 65 : seen), "reflagged FIFO suffix");
        },false,clock,Hooks{}) == 33 && seen==65 && ctx.task_in_->all_quiesced(),
              "refill eligible only in next sweep");
    }


    struct Fixture {
        std::unique_ptr<Server> server{std::make_unique<Server>()};
        ExLoop loop;
        std::vector<std::unique_ptr<Client>> clients;
        uint64_t time = 0, task_ns = 2'000'000;
        unsigned completed = 0, first_depth = 0, paused = 0;
        // The stretch controls charge a batch tail. Interior S2 samples
        // stay cheap even with the intentionally tiny visit allowance.
        bool tail_charge = false;
        void advance() {
            ++completed;
            if (tail_charge && completed <= prefix) {
                if (!(completed % cost::B)) time += cost::B * task_ns;
            } else time += task_ns;
        }
        static void seed_history(cost::Worker& worker) {
            for (auto name : {"GET","SET","MGET","MSET","HGETALL","LPOS","SORT",
                              "BITCOUNT","ZREVRANGE","SMEMBERS","LRANGE"}) {
                const auto id = command_lookup(Slice(name))->id;
                const bool fast = std::string_view(name).ends_with("GET") ||
                                  std::string_view(name).ends_with("SET");
                for (unsigned w = 0; w < cost::widths; ++w) {
                    auto& history = worker.table.cells[id * cost::widths + w];
                    if (fast) history.observe(0,32);
                    else for (int i = 0; i < 4; ++i) history.observe(32*cost::recovery,32);
                }
            }
            for (unsigned seed = 0; seed < 4096; ++seed) {
                std::mt19937_64 stream(seed);
                unsigned blocks = 0;
                while (blocks < prefix/cost::B) {
                    const unsigned offset = stream() & (cost::B-1);
                    if (!offset || offset == cost::B-1) break;
                    ++blocks;
                }
                if (blocks == prefix/cost::B) {
                    worker.sampler = cost::Sampler(seed);
                    return;
                }
            }
            check(false, "interior draw in every GET batch");
        }
        static void mailbox(ExLoop& target) {
            const bool saved = g_ring_epoll_mode;
            g_ring_epoll_mode = true;
            check(target.ring_.init(64), "owner mailbox");
            g_ring_epoll_mode = saved;
        }
        explicit Fixture(ThreadMode mode = ThreadMode::Fused, int atomic = -1, bool timed = true,
                         unsigned workers = 8, bool pipeline = false) {
            cpu_set_t cpus;
            CPU_ZERO(&cpus);
            check(sched_getaffinity(0, sizeof(cpus), &cpus) == 0, "test affinity");
            std::string domain;
            unsigned count = 0;
            for (int cpu = 0; cpu < CPU_SETSIZE && count < workers; ++cpu) {
                if (!CPU_ISSET(cpu, &cpus)) continue;
                if (count++) domain += '+';
                domain += std::to_string(cpu);
            }
            check(count == workers && server->topo_.declare(domain.c_str()), "fixture CPUs");
            check(mode == ThreadMode::Fused ? server->placement_.build_fused(server->topo_, nullptr)
                                           : server->placement_.build_fused(server->topo_, nullptr), "placement");
            check(server->placement_.total_threads() == workers, "roles");
            Config cfg;
            cfg.thread_mode = mode;
            cfg.shards = pipeline ? cfg_default_shards(workers) : 16;
            if (!timed) cfg.slowlog_log_slower_than = -1;
            if (atomic >= 0) {
                cfg.key_lb = cfg.client_lb = 0;
                cfg.atomic = atomic;
            }
            if constexpr (kSingleDatabase) cfg.databases = 1;
            if constexpr (kStrictBuild) cfg.strict_order = 1;
            check(cfg.thread_mode == mode && !cfg.read_local && !cfg.reorder, "ordinary release path");
            check(server->init(cfg), "in-memory initialization");
            loop.srv_ = server.get();
            loop.self_ = &server->thread(0);
            mailbox(loop);
            for (unsigned i = 0; i < workers; ++i) {
                seed_history(server->reorder_learning()->workers[i]);
                server->fused_drain_budget(i).sweep->cost.seed(1000,0);
            }
            check(loop.self_->init_task_inbox_local_fused(), "executor inbox");
            loop.cached_now_ms_ = 1000;
            command_bind_server(server.get());
            loop.refresh_live_config();
            loop.bind_fused_completion(this, [](void* context, Client*) {
                auto& f = *static_cast<Fixture*>(context);
                // A read that pauses tells its connection as well (Client::paused_reads), and is not done.
                unsigned paused = 0;
                for (const auto& c : f.clients) paused += c->paused_reads().load();
                if (std::exchange(f.paused, paused) < paused) return;
                if (!f.completed) f.first_depth = f.loop.self_->task_in_->depth(0);
                f.advance();
            });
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
        void fill(unsigned count, bool slow = false) {
            const int32_t sid = loop.self_->shards().front()->id();
            for (unsigned i = 0; i < count; ++i) {
                auto c = std::make_unique<Client>(-1);
                c->set_id(clients.size() + 1);
                c->set_ifid_thread(0);
                c->set_wb_slot(loop.self_->assign_wb_slot(c.get()));
                Op* op = c->rob().acquire<false>();
                check(op && op->push_arg(slow ? Slice("LPOS") : Slice("GET")) &&
                      op->push_arg(Slice("absent")) && (!slow || op->push_arg(Slice("x"))), "read arguments");
                op->spec = command_lookup(op->arg(0));
                op->shard = sid;
                op->hash = FlatStore::hash_key(op->arg(1));
                op->state.store(OpState::Issued);
                c->rob().publish();
                check(loop.self_->post_task_quiet(0, {c.get(), 0, sid, nullptr}, loop.self_->sig()), "read post");
                clients.push_back(std::move(c));
            }
            loop.self_->flush_task_notify(0, loop.ring_, loop.self_->sig());
        }
        void retire() {
            for (auto& c : clients) {
                check(c->rob().drain([](Op& op) {
                    check(std::string(op.reply.data(), op.reply.size()) == "$-1\r\n", "missing read reply unchanged");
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
                if (body.find(row) == std::string::npos) {
                    const auto start = body.find("\r\nfused_drain_");
                    std::fprintf(stderr, "expected %s, got %.128s\n", row.c_str(),
                                 start == std::string::npos ? "no drain fields" : body.c_str()+start);
                    check(false, name);
                }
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

    enum class Schedule { Unbounded, Cut, Progress };

    struct ScatterFixture : Fixture {
        FusedExLoop peer;
        ScatterArenaPool pool;
        std::string a, b;

        ScatterFixture(int atomic, bool timed) : Fixture(ThreadMode::Fused, atomic, timed) {
            check(loop.slowlog_armed_ == timed, "requested commit boundary");
            peer.srv_ = server.get();
            peer.self_ = &server->thread(1);
            check(peer.self_->init_task_inbox_local_fused(), "peer inbox");
            Fixture::mailbox(peer);
            peer.refresh_live_config();
            peer.bind_fused_completion(nullptr, [](void*, Client*) { check(false, "peer finished first"); });
            auto key = [&](int sid) {
                for (unsigned i = 0; i < 4096; ++i) {
                    auto name = "chain-" + std::to_string(i);
                    if (server->router().shard_of(FlatStore::hash_key(Slice(name))) == sid) return name;
                }
                check(false, "chain key placement");
                return std::string{};
            };
            a = key(loop.self_->shards().front()->id());
            b = key(peer.self_->shards().front()->id());
        }

        void post_group(Client& c, const ScatterDispatch& dispatch) {
            const auto id = c.rob().dispatch_id();
            c.rob().publish();
            for (unsigned j = 0; j < 2; ++j) {
                const auto sid = xshard_dispatch_shard(dispatch, j);
                auto& target = server->thread(server->worker_of_shard(sid));
                const Task task{&c, id, sid, dispatch.state};
                check(target.post_task_quiet(0, task, loop.self_->sig()), "group post");
            }
        }

        template <bool Private>
        void drain_peer(unsigned total) {
            for (auto* target : {loop.self_, peer.self_})
                target->flush_task_notify(0, loop.ring_, loop.self_->sig());
            command_set_local_context(nullptr, peer.self_);
            virtual_ns = &time;
            check(peer.drain_tasks<32, Private>(false) == total && !peer.xshard_commit_pending_ &&
                  peer.self_->task_in_->all_quiesced(), "peer completes its half of every group");
            virtual_ns = nullptr;
            command_set_local_context(nullptr, loop.self_);
        }

        template <bool Private>
        unsigned first_turn(bool unmasked, Schedule schedule) {
            if (schedule == Schedule::Progress) return drain<Private>(unmasked);
            auto execute = [&](auto& batch, unsigned n) { loop.exec_batch<Private>(batch, n); };
            if (schedule == Schedule::Cut) {
                const auto depth = loop.self_->task_in_->depth(0);
                server->fused_drain_budget(0).sweep->cost.seed(1,
                    kGenthreadExBatchOps * (limit_ns / (depth * kGenthreadExBatchOps)));
            }
            virtual_ns = &time;
            const auto ran = schedule == Schedule::Unbounded
                ? unbounded<Private>(*loop.self_, unmasked, execute)
                : loop.self_->drain_tasks_budgeted<Private>(server->fused_drain_budget(0), execute,
                                                            unmasked, [&] { return time; }, Hooks{});
            virtual_ns = nullptr;
            return ran;
        }
    };

    // A peer has installed every MSET. The last owner reaches 1 ms with
    // 16 commits (already flushed with default slowlog timing) and either
    // eight installs or one reader outstanding.
    // All versions on the peer name the same key. Count the actual list
    // seen by the resolver after one identical floor refresh and owner sweep.
    template <bool Private>
    static unsigned chain_after_cut(bool unmasked, bool reader, bool timed, Schedule schedule) {
        ScatterFixture f(1, timed);
        auto& s = *f.server;
        auto& owner = *f.loop.self_;
        auto& budget = s.fused_drain_budget(0);
        auto& peer = f.peer;
        auto& pool = f.pool;
        const auto& a = f.a;
        const auto& b = f.b;
        auto& shard = *peer.self_->shards().front();
        auto& store = shard.store();
        const auto hash = FlatStore::hash_key(Slice(b));
        const auto cut = s.atomic_snapshot();
        const unsigned writes = reader ? 16 : 24, total = writes + reader;
        // These groups must all be in flight before either drain. The adaptive window counts keys.
        s.window_climb().limit = 2 * writes;
        f.fill(prefix - 16);
        const unsigned completions = timed ? prefix : prefix - 16;
        f.task_ns = (limit_ns + completions - 1) / completions;
        std::vector<std::unique_ptr<Client>> groups;
        for (unsigned i = 0; i < total; ++i) {
            const bool write = i < writes;
            Client& c = *groups.emplace_back(std::make_unique<Client>(-1));
            c.set_id(1000 + i);
            c.set_ifid_thread(0);
            c.set_wb_slot(owner.assign_wb_slot(&c));
            auto* op = c.rob().acquire<false>();
            check(op && op->push_arg(write ? Slice("MSET") : Slice("MGET")), "group verb");
            for (const auto* k : {&a, &b})
                check(op->push_arg(Slice(*k)) && (!write || op->push_arg(Slice("v"))), "group args");
            op->spec = command_lookup(op->arg(0));
            op->state.store(OpState::Issued);
            ScatterDispatch dispatch;
            check(xshard_prepare(s, *op, pool, 0, c.id(), dispatch, false, &c) == ScatterPrepare::Ready &&
                  dispatch.atomic_write == write && dispatch.nshards == 2, "real two-shard group");
            op->attach_scatter_state(dispatch.state);
            if (write) {
#if TOMO_STRICT_BUILD
                order::publish_nb(c, *op, dispatch.barrier, cut);
#endif
                c.atomic_group_started();
            }
            f.post_group(c, dispatch);
        }
        f.drain_peer<Private>(total);
        check(store.atomic_pending_entries() == writes && s.atomic_snapshot() == cut &&
              s.atomic_read_floor() == (reader ? cut + 1 : UINT64_MAX), "all peer installs armed");
        const auto ran = f.first_turn<Private>(unmasked, schedule);
        const bool delayed = schedule == Schedule::Cut;
        check(ran == prefix + (delayed ? 0 : total - 16) && budget.hits == delayed,
              "armed cut and exact first-pass FIFO length");
        const auto published = schedule == Schedule::Progress ? writes : timed ? (delayed ? 16u : writes) : 0u;
        check(s.atomic_commit_drawn() == cut + published, "queued decisions flushed at the cut");
        f.loop.flush_xshard_commits();
        auto sweep = [&] {
#if TOMO_STRICT_BUILD
            s.ord_poll(0);
            s.ord_poll(1);
#endif
            pool.refresh_snapshot_floor(s, 0);
            command_set_local_context(nullptr, peer.self_);
            peer.atomic_cleanup_cycle(256);
            command_set_local_context(nullptr, &owner);
            f.loop.atomic_cleanup_cycle(256);
        };
        sweep();
        check(s.atomic_read_floor() == (delayed && reader ? cut + 1 : UINT64_MAX),
              "only an outstanding final MGET fragment keeps the floor");
        unsigned chain = 0;
        // Cancellation now skips covered versions. Count the full chain retained by the read cut.
        store.atomic_visit_unit_records(hash, Slice(b), false, [&](auto&) { ++chain; });
        check(chain == store.atomic_pending_entries() && store.atomic_resolve(hash, Slice(b), s.atomic_snapshot()),
              "measure real occurrences at a readable committed key");
        if (delayed) {
            check(f.drain<Private>(false) == total - 16, "cut suffix runs on the next turn");
            f.loop.flush_xshard_commits();
            sweep();
        }
        check(!store.atomic_pending_entries() && !owner.shards().front()->store().atomic_pending_entries() &&
              s.atomic_snapshot() == cut + writes && s.atomic_read_floor() == UINT64_MAX,
              "all decisions published once and both lists collapsed");
        f.retire();
        for (auto& c : groups) {
            check(c->rob().drain([&](Op& op) {
                xshard_retire(s, owner, f.loop.ring_, *c, op, pool, 0, nullptr, nullptr, nullptr);
                const std::string reply(op.reply.data(), op.reply.size());
                check(reply == (op.cmd_name().eq_icase("mset") ? "+OK\r\n" : "*2\r\n$-1\r\n$-1\r\n"),
                      "write succeeds and both halves of MGET retain the admission snapshot");
            }) == 1, "one scatter retirement");
            owner.release_wb_slot(c->wb_slot());
        }
        check(!s.atomic_inflight() && !pool.deferred_waiting(), "no leaked credits or pins");
        return chain;
    }

    // Exercise the real continuation with a request already at the
    // deadline, or one arriving inside the first extra batch.
    template <bool Private>
    static void control_cut(bool audit, bool during) {
        ScatterFixture f(1, true);
        auto& s = *f.server;
        auto& owner = *f.loop.self_;
        f.fill(prefix);
        std::vector<std::unique_ptr<Client>> writers;
        constexpr unsigned groups = 64;
        s.window_climb().limit = 2 * groups;  // two keys per group, as in chain_after_cut
        for (unsigned j = 0; j < groups; ++j) {
            auto& c = *writers.emplace_back(std::make_unique<Client>(-1));
            c.set_id(1000 + j);
            c.set_ifid_thread(0);
            c.set_wb_slot(owner.assign_wb_slot(&c));
            auto* op = c.rob().acquire<false>();
            check(op && op->push_arg(Slice("MSET")) && op->push_arg(Slice(f.a)) &&
                  op->push_arg(Slice("v")) && op->push_arg(Slice(f.b)) && op->push_arg(Slice("v")),
                  "control arguments");
            op->spec = command_lookup(op->arg(0));
            op->state.store(OpState::Issued);
            ScatterDispatch d;
            check(xshard_prepare(s, *op, f.pool, 0, c.id(), d, false, &c) == ScatterPrepare::Ready &&
                  d.atomic_write && d.nshards == 2, "control atomic group");
            op->attach_scatter_state(d.state);
#if TOMO_STRICT_BUILD
            order::publish_nb(c, *op, d.barrier, s.atomic_snapshot());
#endif
            c.atomic_group_started();
            f.post_group(c, d);
        }
        f.drain_peer<Private>(groups);
        f.task_ns = cheap_ns;
        f.loop.bind_fused_completion(&f, [](void* ptr, Client*) {
            auto& f = *static_cast<ScatterFixture*>(ptr);
            f.advance();
            if (f.completed == prefix + 1 && f.task_ns) f.loop.self_->stop_flag().store(true);
        });
        f.tail_charge = true;
        if (!during) s.lb_start_shard_drain();
        s.fused_drain_budget(0).sweep->cost.seed(1, kGenthreadExBatchOps *
            (limit_ns / ((prefix + groups) * kGenthreadExBatchOps)));
        const unsigned n = f.drain<Private>(audit);
        std::printf("control private=%d audit=%d during=%d ran=%u left=%u\n", Private, audit,
                    during, n, owner.task_in_->depth(0));
        check(n == prefix + (during ? 32u : 0u) && f.completed == n && owner.task_in_->depth(0) == prefix + groups - n &&
              s.fused_drain_budget(0).hits == 1 && s.fused_drain_budget(0).capped_batches == 1 &&
              xshard_drain_progress(*owner.task_in_->front(0)), "pending control stops at batch boundary");
        if (during) check(owner.stop_flag().exchange(false), "control arrived in extra batch");
        else s.lb_stage_.store(LbStage::Idle);
        f.task_ns = 0;
        check(f.drain<Private>(false) == prefix + groups - n && owner.task_in_->all_quiesced(), "resume FIFO after control");
        owner.stop_flag().store(false);
        f.loop.flush_xshard_commits();
        f.retire();
        for (auto& c : writers) {
            check(c->rob().drain([&](Op& op) {
                xshard_retire(s, owner, f.loop.ring_, *c, op, f.pool, 0, nullptr, nullptr, nullptr);
                check(std::string(op.reply.data(), op.reply.size()) == "+OK\r\n", "control MSET reply");
            }) == 1, "retire control write");
            owner.release_wb_slot(c->wb_slot());
        }
        for (unsigned i = 0; i < s.nshards(); ++i) s.shard(i).store().atomic_shutdown_release_records();
        f.pool.reap_deferred(UINT32_MAX);
        check(!s.atomic_inflight(), "no credit held after control");
    }

    template <bool Private>
    static void atomic_cut(bool unmasked) {
        // Strict standalone MGET collects and certifies current M. Its lean
        // gather has no snapshot to unregister (only an admission slot).
        for (bool reader : {false, true}) {
            if (kStrictBuild && reader) continue;
            for (bool timed : {false, true}) {
                const auto uncut = chain_after_cut<Private>(unmasked, reader, timed, Schedule::Unbounded);
                const auto cut = chain_after_cut<Private>(unmasked, reader, timed, Schedule::Cut);
                const auto progress = chain_after_cut<Private>(unmasked, reader, timed, Schedule::Progress);
                std::printf("atomic chain %s private=%d audit=%d timed=%d unbounded=%u cut=%u progress=%u\n",
                            reader ? "MGET" : "MSET", Private, unmasked, timed, uncut, cut, progress);
                check(!uncut && cut == (reader ? 16u : 8u) && !progress,
                      "postponing a last fragment extends the peer chain for one turn");
            }
        }
    }

#if !TOMO_STRICT_BUILD  // Strict boot requires --atomic 1.
    // The peer runs the entire pipeline first. At exactly 1 ms the final
    // owner faces a non-atomic MSET. The previous predicate stopped here,
    // even though the MGET behind it already qualified by holding a cut.
    template <bool Private>
    static unsigned unfinished_after_cut(bool unmasked, bool timed, Schedule schedule) {
        ScatterFixture f(0, timed);
        auto& s = *f.server;
        auto& owner = *f.loop.self_;
        check(!s.atomic_mode_state(), "atomics off without residual groups");
        f.fill(prefix);
        f.task_ns = cheap_ns;
        Client c(-1);
        c.set_id(1000);
        c.set_ifid_thread(0);
        c.set_wb_slot(owner.assign_wb_slot(&c));
        constexpr struct { const char* verb; const char* reply; } pipeline[] = {
            {"MSET", "+OK\r\n"}, {"MGET", "*2\r\n$1\r\nv\r\n$1\r\nv\r\n"},
            {"EXISTS", ":2\r\n"}, {"TOUCH", ":2\r\n"}, {"DEL", ":2\r\n"},
            {"MSET", "+OK\r\n"}, {"UNLINK", ":2\r\n"}, {"MGET", "*2\r\n$-1\r\n$-1\r\n"},
        };
        constexpr unsigned total = std::size(pipeline);
        for (const auto& row : pipeline) {
            auto* op = c.rob().acquire<false>();
            check(op && op->push_arg(Slice(row.verb)), "pipeline verb");
            const bool set = op->arg(0).eq_icase("mset");
            for (const auto* k : {&f.a, &f.b})
                check(op->push_arg(Slice(*k)) && (!set || op->push_arg(Slice("v"))), "two keys");
            op->spec = command_lookup(op->arg(0));
            op->state.store(OpState::Issued);
            ScatterDispatch dispatch;
            check(xshard_prepare(s, *op, f.pool, 0, c.id(), dispatch, false, &c) == ScatterPrepare::Ready &&
                  !dispatch.atomic_write && !dispatch.barrier && dispatch.nshards == 2,
                  "two shards without atomic admission or a pipeline barrier");
            op->attach_scatter_state(dispatch.state);
            f.post_group(c, dispatch);
        }
        f.drain_peer<Private>(total);
        check(!f.completed && !s.atomic_inflight() && s.atomic_fanout_cuts() == 4 &&
              s.atomic_read_floor() == s.atomic_snapshot() + 1, "four fan-out reads still hold cuts");
        const auto ran = f.first_turn<Private>(unmasked, schedule);
        unsigned pending = 0;
        for (unsigned i = 0; i < total; ++i)
            pending += c.rob().at(i).state.load(std::memory_order_acquire) != OpState::Done;
        const auto& budget = s.fused_drain_budget(0);
        check(ran == f.completed && ran + pending == prefix + total && f.first_depth == prefix - 32 + total &&
              owner.task_in_->depth(0) == pending && budget.hits == (schedule == Schedule::Cut) &&
              budget.capped_batches == (schedule == Schedule::Cut), "one queued final fragment per unfinished reply");
        f.pool.refresh_snapshot_floor(s, 0);
        check((s.atomic_read_floor() != UINT64_MAX) == bool(pending), "cuts follow unfinished reads");
        if (pending) {
            check(c.rob().drain([](Op&) {}) == 0 && owner.notified_task_depth_capped(64) == pending,
                  "unfinished head blocks retirement and suffix is reflagged");
            check(f.drain<Private>(false) == pending, "next masked turn completes the pipeline");
        }
        unsigned index = 0;
        check(c.rob().drain([&](Op& op) {
            xshard_retire(s, owner, f.loop.ring_, c, op, f.pool, 0, nullptr, nullptr, nullptr);
            check(std::string(op.reply.data(), op.reply.size()) == pipeline[index++].reply,
                  "ordered two-key replies across the cut");
        }) == total && c.rob().quiesced() && owner.task_in_->all_quiesced() &&
              s.atomic_read_floor() == UINT64_MAX && !f.pool.deferred_waiting(), "all replies retired once");
        owner.release_wb_slot(c.wb_slot());
        f.retire();
        return pending;
    }

    template <bool Private>
    static void non_atomic_cut(bool unmasked) {
        for (bool timed : {false, true}) {
            const auto uncut = unfinished_after_cut<Private>(unmasked, timed, Schedule::Unbounded);
            const auto cut = unfinished_after_cut<Private>(unmasked, timed, Schedule::Cut);
            const auto progress = unfinished_after_cut<Private>(unmasked, timed, Schedule::Progress);
            std::printf("atomic off unfinished private=%d audit=%d timed=%d unbounded=%u cut=%u progress=%u\n",
                        Private, unmasked, timed, uncut, cut, progress);
            check(!uncut && cut == 8 && !progress, "non-atomic MSET must not strand the pipeline");
        }
    }

    // One closed pipeline per connection, spread evenly over producers. Pick
    // distinct shards in round-robin order so each inbox has exactly the
    // same work. Run every owner but zero first. Each unfinished command
    // then has either four (8 workers) or one (16 workers) fragments left.
    static unsigned deep_pipeline(unsigned workers, unsigned depth, unsigned keys, bool audit) {
        constexpr unsigned connections = 256;
        const unsigned shards = cfg_default_shards(workers);
        // At 8 x 32 x 32 each producer has four physical inboxes' worth
        // of work per owner. Drain three cohorts first. In the last one
        // producer seven publishes its second half during its own visit.
        const bool refill = depth == 32 && keys == 32;
        const unsigned cohort = refill ? 64 : connections;
        const unsigned tasks = cohort * depth * keys / workers;
        const unsigned per_lane = tasks / workers;
        Fixture f(ThreadMode::Fused, 0, true, workers, true);
        auto& s = *f.server;
        auto& owner = *f.loop.self_;
        auto pools = std::make_unique<ScatterArenaPool[]>(workers);
        auto peers = std::make_unique<FusedExLoop[]>(workers);
        for (unsigned i = 1; i < workers; ++i) {
            auto& peer = peers[i];
            peer.srv_ = &s;
            peer.self_ = &s.thread(i);
            check(peer.self_->init_task_inbox_local_fused(), "pipeline inbox");
            Fixture::mailbox(peer);
            peer.refresh_live_config();
            peer.bind_fused_completion(nullptr, [](void*, Client*) {});
        }
        std::vector<std::string> names(shards);
        unsigned placed = 0;
        for (unsigned i = 0; placed < shards && i < 16384; ++i) {
            auto name = "deep-" + std::to_string(i);
            auto& slot = names[s.router().shard_of(FlatStore::hash_key(Slice(name)))];
            if (!slot.empty()) continue;
            slot = std::move(name);
            ++placed;
        }
        check(placed == shards, "one key per shard");
        const std::string values[]{std::string(256, 'a'), std::string(256, 'b')};
        std::string reads[2];
        for (unsigned v = 0; v < 2; ++v) {
            reads[v] = "*" + std::to_string(keys) + "\r\n";
            for (unsigned k = 0; k < keys; ++k) reads[v] += "$256\r\n" + values[v] + "\r\n";
        }
        f.task_ns = 0;
        virtual_ns = &f.time;
        std::vector<Task> arrivals;
        const unsigned late = workers - 1;
        for (unsigned i = 0; i < connections; ++i) {
            if (i && i % cohort == 0) {
                for (unsigned t = 0; t < workers; ++t) {
                    command_set_local_context(nullptr, &s.thread(t));
                    auto& loop = t ? peers[t] : f.loop;
                    check(loop.drain_tasks<32, true>(true) == tasks, "full earlier cohort");
                }
            }
            const unsigned p = i % cohort / (cohort / workers);
            auto& io = s.thread(p);
            command_set_local_context(nullptr, &io);
            Client& c = *f.clients.emplace_back(std::make_unique<Client>(-1));
            c.set_id(i + 1);
            c.set_ifid_thread(p);
            c.set_wb_slot(io.assign_wb_slot(&c));
            for (unsigned j = 0; j < depth; ++j) {
                const bool write = j % 2 == 0;
                auto* op = c.rob().acquire<false>();
                check(op && op->push_arg(write ? Slice("MSET") : Slice("MGET")), "pipeline verb");
                for (unsigned k = 0; k < keys; ++k)
                    check(op->push_arg(Slice(names[(i * keys + k) % shards])) &&
                          (!write || op->push_arg(Slice(values[(j / 2) % 2]))), "pipeline arguments");
                op->spec = command_lookup(op->arg(0));
                op->state.store(OpState::Issued);
                ScatterDispatch d;
                check(xshard_prepare(s, *op, pools[p], p, c.id(), d, false, &c) == ScatterPrepare::Ready &&
                      !d.atomic_write && !d.barrier && d.nshards == keys, "atomics-off fan-out");
                op->attach_scatter_state(d.state);
                c.rob().publish();
                for (unsigned k = 0; k < keys; ++k) {
                    const auto sid = xshard_dispatch_shard(d, k);
                    auto& target = s.thread(s.worker_of_shard(sid));
                    const Task task{&c, j, sid, d.state};
                    if (refill && i >= connections - cohort / workers / 2)
                        arrivals.push_back(task);
                    else
                        check(target.post_iofused_task_quiet(p, task, io.sig()), "fragment post");
                }
            }
        }
        check(!s.atomic_mode_state() && s.atomic_fanout_cuts() == connections * depth / 2,
              "all reads admitted with atomics off");
        const unsigned deferred = refill ? per_lane / 2 : 0;
        check(arrivals.size() == workers * deferred, "staged producer suffix");
        for (unsigned i = 0; i < workers; ++i) {
            auto& target = s.thread(i);
            for (unsigned p = 0; p < workers; ++p) {
                check(target.task_in_->depth(p) == per_lane - (p == late ? deferred : 0),
                      "balanced initial producer lanes");
                if (i || !audit) target.flush_task_notify(p, f.loop.ring_, s.thread(p).sig());
            }
            if (!i) continue;
            command_set_local_context(nullptr, &target);
            check(peers[i].drain_tasks<32, true>() == tasks - deferred && target.task_in_->all_quiesced(),
                  "other owners have no queued fragments");
        }

        // Four virtual ms of uniform work. Both old deadlines land
        // exactly on batch boundaries, far below the adaptive threshold.
        command_set_local_context(nullptr, &owner);
        auto& budget = s.fused_drain_budget(0);
        unsigned inspected = 0, executed = 0;
        auto execute = [&](auto& batch, unsigned n) {
            check(n == 32, "only full batches at the ordinary cap");
            f.loop.exec_batch<true>(batch, n);
            executed += n;
            f.time = 4 * limit_ns * executed / tasks;
            if (refill && executed == late * per_lane + 32) {
                check(budget.capped_batches == 0 && owner.task_in_->depth(late) == per_lane - deferred - 32,
                      "refill occurs inside a fast continuation visit");
                for (auto& task : arrivals)
                    check(s.thread(s.worker_of_shard(task.shard)).post_iofused_task_quiet(
                              late, task, s.thread(late).sig()), "concurrent producer fits the physical lane");
                for (unsigned t = 1; t < workers; ++t) {
                    command_set_local_context(nullptr, &s.thread(t));
                    check(peers[t].drain_tasks<32, true>(true) == deferred, "all other owners finish the refill");
                }
                command_set_local_context(nullptr, &owner);
                owner.flush_task_notify(late, f.loop.ring_, s.thread(late).sig());
                arrivals.clear();
            }
            return FusedDrainBudget::Service{};  // ordinary fragments
        };
        auto progress = [&](const Task& head, unsigned held) {
            check(f.loop.xshard_retries_.empty() && xshard_drain_progress(head), "eligible FIFO head");
            if (!held) f.loop.flush_xshard_commits();
            ++inspected;
            return true;
        };
        const auto ran = owner.drain_tasks_budgeted<true>(
            budget, execute, audit, [&] { return f.time; }, progress);
        virtual_ns = nullptr;
        unsigned pending = 0, queued = 0;
        for (auto& c : f.clients)
            for (unsigned j = 0; j < depth; ++j)
                pending += c->rob().at(j).state.load(std::memory_order_acquire) != OpState::Done;
        for (unsigned p = 0; p < workers; ++p) {
            queued += owner.task_in_->depth(p);
            if (auto* head = owner.task_in_->front(p))
                check(xshard_drain_progress(*head), "remaining head still eligible");
        }
        std::printf("deep pipeline workers=%u depth=%u keys=%u audit=%d us=%llu queued=%u pending=%u\n",
                    workers, depth, keys, audit, (unsigned long long)budget.max_us.load(), queued, pending);
        check(arrivals.empty() && !budget.hits && !budget.capped_batches && !inspected &&
              ran + queued == tasks && queued == deferred &&
              queued == pending * std::max(1u, keys / workers), "only late arrivals remain");
        check(budget.max_us == f.time / 1000 && f.time == ran * 4 * limit_ns / tasks,
              "virtual elapsed time includes every batch");
        if (queued) {
            check(owner.notified_task_depth_capped(tasks) == queued, "cut suffix reflagged");
            check(f.drain<true>(false) == queued, "control completes on the next turn");
        }
        for (auto& c : f.clients) {
            const unsigned p = c->ifid_thread();
            auto& io = s.thread(p);
            command_set_local_context(nullptr, &io);
            unsigned j = 0;
            check(c->rob().drain([&](Op& op) {
                xshard_retire(s, io, f.loop.ring_, *c, op, pools[p], p, nullptr, nullptr, nullptr);
                check(std::string(op.reply.data(), op.reply.size()) ==
                      (j % 2 ? reads[(j / 2) % 2] : "+OK\r\n"), "ordered full-size replies");
                ++j;
            }) == depth && c->rob().quiesced(), "pipeline retired exactly once");
            io.release_wb_slot(c->wb_slot());
        }
        check(owner.task_in_->all_quiesced() && s.atomic_read_floor() == UINT64_MAX, "no fragment or read pin");
        return queued == deferred ? 0 : pending;
    }
#endif

    // Exercise the head predicate with actual lowered commands. No task is
    // posted, so each prepared state can be abandoned after the inspection.
    static void scatter_heads() {
        ScatterFixture f(1, true);
        auto probe = [&](std::initializer_list<Slice> args) {
            Client c(-1);
            c.set_id(1000);
            c.set_ifid_thread(0);
            auto* op = c.rob().acquire<false>();
            check(op != nullptr, "scatter head ROB slot");
            for (auto arg : args) check(op->push_arg(arg), "scatter head argument");
            op->spec = command_lookup(op->arg(0));
            ScatterDispatch dispatch;
#if TOMO_STRICT_BUILD
            order::strict_lean_request = op->arg(0).eq_icase("mget");
#endif
            check(xshard_prepare(*f.server, *op, f.pool, 0, c.id(), dispatch, false, &c) ==
                  ScatterPrepare::Ready && dispatch.nshards, "real scatter head");
#if TOMO_STRICT_BUILD
            if (order::strict_lean_request)
                check(f.server->atomic_read_floor() == UINT64_MAX, "lean MGET holds no snapshot");
            order::strict_lean_request = false;
#endif
            const Task head{&c, 0, xshard_dispatch_shard(dispatch, 0), dispatch.state};
            check(!xshard_drain_progress(head), "opaque payload without ROB scatter marker");
            op->attach_scatter_state(dispatch.state);
            check(xshard_drain_progress(head), "top-level scatter regardless of cost class");
            op->detach_scatter_state();
            xshard_abandon_unpublished(dispatch.state, f.pool, 0);
        };
        const Slice a(f.a), b(f.b);
        probe({Slice("MGET"), a, b});
        probe({Slice("MSETNX"), a, Slice("v"), b, Slice("v")});
        probe({Slice("SMOVE"), a, b, Slice("member")});
        probe({Slice("LMOVE"), a, b, Slice("LEFT"), Slice("RIGHT")});
        probe({Slice("RPOPLPUSH"), a, b});
        probe({Slice("SORT"), a, Slice("STORE"), b});
        probe({Slice("KEYS"), Slice("*")});
        check(!f.server->atomic_inflight() && f.server->atomic_read_floor() == UINT64_MAX,
              "scatter probes release admissions and snapshots");
    }

    // Replay these schedules against the archived pre8 harness too. Costs
    // are deterministic inputs, advanced only by actual executor completion.
    // Validate the data and wire shape independently of the timing oracle.
    enum class Shape { TopTen, Range, Members, ListMiss, Bits, Sorted, Script, Hash, BigRange };

    static std::string wire_reply(const Op& op) {
        std::string wire;
        if (op.direct_len) wire.append(op.direct, op.direct_len);
        wire.append(op.reply.data(), op.reply.size());
        if (op.reply_code_) {
            char buf[64];
            wire.append(buf, format_reply_code(buf, op.reply_code_, op.reply_ival_));
        }
        return wire;
    }

    static void workload(Shape shape, bool audit, bool /*pre8*/) {
        Fixture f(ThreadMode::Fused, 1, !audit);
        auto& owner = *f.loop.self_;
        auto& shard = *owner.shards().front();
        std::string key;
        for (unsigned i = 0; i < 4096; ++i) {
            key = "drain-" + std::to_string(i);
            if (f.server->router().shard_of(FlatStore::hash_key(Slice(key))) == shard.id()) break;
        }
        const auto hash = FlatStore::hash_key(Slice(key));
        check(f.server->router().shard_of(hash) == shard.id(), "workload key placement");
        using Args = std::vector<std::string>;
        auto prepare = [&](Op& op, const Args& args) {
            for (const auto& arg : args) check(op.push_arg(Slice(arg)), "workload arguments");
            op.spec = command_lookup(op.arg(0));
            check(op.spec, "registered workload");
            op.shard = shard.id();
            op.hash = hash;
            if (args[0] == "SORT") op.mark_local_xshard();
        };
        auto seed = [&](const Args& args, std::string expected) {
            Op op;
            prepare(op, args);
            op.spec->handler(shard, op);
            check(wire_reply(op) == expected, "populated workload");
        };
        auto bulk = [](const std::string& value) {
            return "$" + std::to_string(value.size()) + "\r\n" + value + "\r\n";
        };
        Args args;
        std::string expected;
        const bool cheap = shape == Shape::TopTen || shape == Shape::Range || shape == Shape::Members;
        if (shape == Shape::TopTen) {
            Args z{"ZADD", key};
            for (int i = 0; i < 100; ++i) {
                z.push_back(std::to_string(i));
                z.push_back("m" + std::to_string(i));
            }
            seed(z, ":100\r\n");
            args = {"ZREVRANGE", key, "0", "9"};
            expected = "*10\r\n";
            for (int i = 99; i >= 90; --i) expected += bulk("m" + std::to_string(i));
        } else if (shape == Shape::Members || shape == Shape::Range) {
            const bool members = shape == Shape::Members;
            Args add{members ? "SADD" : "RPUSH", key};
            expected = "*10\r\n";
            for (int i = 0; i < 10; ++i) {
                add.push_back("m" + std::to_string(i));
                expected += bulk(add.back());
            }
            seed(add, ":10\r\n");
            args = members ? Args{"SMEMBERS", key} : Args{"LRANGE", key, "0", "9"};
        } else if (shape == Shape::ListMiss) {
            Args push{"RPUSH", key};
            push.resize(1002, "x");
            for (unsigned n = 1000; n <= 100000; n += 1000)
                seed(push, ":" + std::to_string(n) + "\r\n");
            seed({"LLEN", key}, ":100000\r\n");
            args = {"LPOS", key, "absent"};
            expected = "$-1\r\n";
        } else if (shape == Shape::Bits) {
            seed({"SET", key, std::string(256 * 1024, char(0xff))}, "+OK\r\n");
            args = {"BITCOUNT", key};
            expected = ":2097152\r\n";
        } else if (shape == Shape::Script) {
            args = {"EVAL", "local s=0 for i=1,10000 do s=s+i end return s", "0"};
            expected = ":50005000\r\n";
        } else if (shape == Shape::Hash) {
            Args set{"HSET", key};
            for (int i = 0; i < 1000; ++i) {
                set.push_back("field-" + std::to_string(i));
                set.push_back("value-" + std::to_string(i));
            }
            seed(set, ":1000\r\n");
            args = {"HGETALL", key};
            // The expanded map can enumerate buckets in either order.
            Op first;
            prepare(first, args);
            first.spec->handler(shard, first);
            expected = wire_reply(first);
            check(expected.starts_with("*2000\r\n"), "large hash reply count");
            size_t length = 7;
            for (unsigned i = 2; i < set.size(); i += 2) {
                const auto pair = bulk(set[i]) + bulk(set[i + 1]);
                check(expected.find(pair) != std::string::npos, "every hash pair present");
                length += pair.size();
            }
            check(expected.size() == length, "exact large hash reply size");
        } else {
            Args push{"RPUSH", key};
            for (int i = 1000; i; --i) push.push_back(std::to_string(i));
            seed(push, ":1000\r\n");
            args = shape == Shape::Sorted ? Args{"SORT", key} : Args{"LRANGE", key, "0", "-1"};
            expected = "*1000\r\n";
            for (int i = 1; i <= 1000; ++i)
                expected += bulk(std::to_string(shape == Shape::Sorted ? i : 1001 - i));
        }

        const unsigned total = cheap ? kInboxSlots : 64;
        for (unsigned i = 0; i < total; i += 16) {
            auto& c = *f.clients.emplace_back(std::make_unique<Client>(-1));
            c.set_id(i + 1);
            c.set_ifid_thread(0);
            c.set_wb_slot(owner.assign_wb_slot(&c));
            for (unsigned j = 0; j < 16; ++j) {
                auto* op = c.rob().acquire<false>();
                check(op, "workload slot");
                prepare(*op, args);
                check(f.loop.owner_late(*op), "late workload on this owner");
                op->state.store(OpState::Issued);
                c.rob().publish();
                check(owner.post_task_quiet(0, {&c, j, shard.id(), nullptr}, owner.sig()), "workload post");
            }
        }
        if (!audit) owner.flush_task_notify(0, f.loop.ring_, owner.sig());
        f.task_ns = cheap ? 3125 : limit_ns / 32;
        const unsigned want = total; // No competition on this isolated owner.
        const unsigned ran = f.drain(audit);
        auto& budget = f.server->fused_drain_budget(0);
        std::printf("workload %s total=%u audit=%d ran=%u hits=%llu ns=%llu\n", args[0].c_str(),
                    total, audit, ran, (unsigned long long)budget.hits.load(), (unsigned long long)f.time);
        // A dequeued command can be suspended at its first slice. Rotate
        // only those continuations. No extra task dequeue is allowed.
        for (unsigned i = 0; i < 64 && f.loop.long_yield_pending_ &&
                                   !f.loop.long_yield_pending_->empty(); ++i) {
            f.loop.long_yield_begin_rotation();
            f.loop.learn_long_yield_rotation();
        }
        check(ran == want && f.completed == ran && f.time == ran * f.task_ns &&
              budget.hits == (want != total) && owner.notified_task_depth_capped(total) == total - ran,
              "actual workload reaches the expected boundary");
        if (ran < total) {
            f.task_ns = 0;
            check(f.drain(false) == total - ran, "workload suffix survives");
        }
        for (auto& c : f.clients) {
            check(c->rob().drain([&](Op& op) {
                check(wire_reply(op) == expected, "complete workload reply");
            }) == 16 && c->rob().quiesced(), "workload replies retired in order");
            owner.release_wb_slot(c->wb_slot());
        }
        check(f.completed == total && owner.task_in_->all_quiesced(), "workload queue empty");
    }

    static void workloads(bool pre8 = false) {
        for (bool audit : {false, true}) {
            for (auto shape : {Shape::TopTen, Shape::Range, Shape::Members, Shape::ListMiss,
                               Shape::Bits, Shape::Sorted, Shape::Hash, Shape::BigRange})
                workload(shape, audit, pre8);
            std::thread(workload, Shape::Script, audit, pre8).join();
        }
    }

    // Queue real depth-16 reads of one ten-field record on one shard. Leave
    // the protected owner history armed, including with policy 1.
    template <bool Private>
    static void hot_hash(bool audit, unsigned bytes, bool ttl = false, bool records = false,
                         bool cheap = false, bool pre8 = false) {
        Fixture f(ThreadMode::Fused, 1);
        auto& owner = *f.loop.self_;
        auto& shard = *owner.shards().front();
        std::string key;
        for (unsigned i = 0; i < 4096; ++i) {
            key = "user" + std::to_string(i);
            if (f.server->router().shard_of(FlatStore::hash_key(Slice(key))) == shard.id()) break;
        }
        Op seed;
        check(seed.push_arg(Slice("HMSET")) && seed.push_arg(Slice(key)), "hash key");
        std::string fields[10], values[10], wire = "*20\r\n";
        for (unsigned i = 0; i < 10; ++i) {
            fields[i] = "field" + std::to_string(i);
            values[i].assign(bytes, char('a' + i));
            check(seed.push_arg(Slice(fields[i])) && seed.push_arg(Slice(values[i])), "hash data");
            wire += "$6\r\n" + fields[i] + "\r\n$" + std::to_string(bytes) + "\r\n" + values[i] + "\r\n";
        }
        seed.spec = command_lookup(seed.arg(0));
        seed.hash = FlatStore::hash_key(seed.key());
        seed.shard = shard.id();
        check(f.server->router().shard_of(seed.hash) == shard.id() &&
              seed.spec->wb_class() == wblat::Write, "one hot hash owner");
        seed.spec->handler(shard, seed);
        check(std::string(seed.reply.data(), seed.reply.size()) == "+OK\r\n", "seed ten fields");
        if (ttl) {
            Op expiry;
            check(expiry.push_arg(Slice("HPEXPIREAT")) && expiry.push_arg(Slice(key)) &&
                  expiry.push_arg(Slice("3000000000000")) && expiry.push_arg(Slice("FIELDS")) &&
                  expiry.push_arg(Slice("1")) && expiry.push_arg(Slice(fields[0])), "expiry args");
            expiry.spec = command_lookup(expiry.arg(0));
            expiry.hash = seed.hash;
            expiry.shard = seed.shard;
            expiry.spec->handler(shard, expiry);
            check(std::string_view(expiry.reply.data(), expiry.reply.size()) == "*1\r\n:1\r\n" &&
                  shard.store().field_expire_count(), "one live hash field deadline");
        }
        if (records) {
            // A different key on this shard is enough to suppress the old
            // waiver. Use a real version, with no active cleanup cycle.
            std::string other;
            for (unsigned i = 0; i < 4096; ++i) {
                other = "mvcc-" + std::to_string(i);
                if (f.server->router().shard_of(FlatStore::hash_key(Slice(other))) == shard.id()) break;
            }
            const auto hash = FlatStore::hash_key(Slice(other));
            void* entry = nullptr;
            auto& store = shard.store();
            check(f.server->router().shard_of(hash) == shard.id() &&
                  store.atomic_prepare_plain(Slice(other), hash, 42, entry), "prepare adjacent version");
            auto* value = kvobj_new_string(Slice(other), Slice("v"));
            check(value, "adjacent version value");
            store.atomic_install_plain(hash, Slice(other), entry, value, 2);
            store.atomic_finish_plain();
            check(store.atomic_has_records() && store.atomic_pending_entries() == 1, "live version");
        }
        const auto* spec = command_lookup(Slice("HGETALL"));
        constexpr unsigned depth = 16;
        (void)pre8;
        const unsigned total = cheap ? kInboxSlots : 64;
        for (unsigned i = 0; i < total / depth; ++i) {
            auto& c = *f.clients.emplace_back(std::make_unique<Client>(-1));
            c.set_id(i + 1);
            c.set_ifid_thread(0);
            c.set_wb_slot(owner.assign_wb_slot(&c));
            for (unsigned j = 0; j < depth; ++j) {
                auto* op = c.rob().acquire<false>();
                check(op && op->push_arg(Slice("HGETALL")) && op->push_arg(Slice(key)), "hash read");
                op->spec = spec;
                check(f.loop.owner_late(*op), "protected hash shape");
                op->shard = seed.shard;
                op->hash = seed.hash;
                op->state.store(OpState::Issued);
                c.rob().publish();
                const Task task{&c, j, seed.shard, nullptr};
                check(Private ? owner.post_iofused_task_quiet(0, task, owner.sig()) :
                                owner.post_task_quiet(0, task, owner.sig()), "hash post");
            }
        }
        if (!audit) owner.flush_task_notify(0, f.loop.ring_, owner.sig());
        f.task_ns = cheap ? 3125 : limit_ns / 32;
        auto& budget = f.server->fused_drain_budget(0);
        // This test needs a protected head through the final gather. With
        // 1024 cheap reads the 32nd draw can otherwise recover the shape
        // before the last few reads. Keep both service times above T.
        budget.sweep->cost.seed(1,0);
        check(f.task_ns >= budget.sweep->cost.threshold(), "hash service reaches T");
        // This clock counts completions inside the gather. A cold large-field class now pauses
        // after fewer than ten rows, so give it one reply's allowance (workloads tests pauses).
        const auto rows = std::size(fields);
        auto& target = slices::targets[slices::sized(slices::Hash, rows * (bytes + fields[0].size()), rows)];
        const auto saved = std::exchange(target.units, rows);
        const unsigned ran = f.drain<Private>(audit);
        target.units = saved;
        check(f.loop.owner_late(f.clients.front()->rob().at(0)), "hash shape stayed protected");
        std::printf("hot HGETALL bytes=%u audit=%d private=%d ttl=%d records=%d ran=%u left=%u hits=%llu us=%llu\n",
                    bytes, audit, Private, ttl, records, ran, owner.task_in_->depth(0), (unsigned long long)budget.hits.load(),
                    (unsigned long long)budget.max_us.load());
        check(ran == f.completed && f.first_depth == total - 1 && ran + owner.task_in_->depth(0) == total &&
              f.time == ran * f.task_ns, "clock driven by actual completions");
        check(bool(shard.store().field_expire_count()) == ttl &&
              shard.store().atomic_has_records() == records, "hash preconditions still armed");
        check(ran == total, "all isolated long reads, no contender");
        f.info(0, (f.time + 999) / 1000, total, 0);
        if (records) shard.store().atomic_shutdown_release_records();
        for (auto& c : f.clients) {
            check(c->rob().drain([&](Op& op) {
                check(std::string_view(op.reply.data(), op.reply.size()) == wire, "exact ten-field reply");
            }) == depth && c->rob().quiesced(), "all hash replies retired");
            owner.release_wb_slot(c->wb_slot());
        }
        check(owner.task_in_->all_quiesced(), "no hash reads stranded");
    }

    static void slow_head(const char* verb, const char* reply, bool audit) {
        Fixture f(ThreadMode::Fused, 1);  // No submission ring for slow scopes.
        auto& owner = *f.loop.self_;
        f.fill(prefix);
        f.loop.bind_fused_completion(&f, [](void* ptr, Client*) {
            auto& f = *static_cast<Fixture*>(ptr);
            f.time += f.completed++ < prefix ? cheap_ns : limit_ns / 32;
        });
        const bool script = !std::strcmp(verb, "EVAL");
        const auto* spec = command_lookup(Slice(verb));
        for (unsigned i = 0; i < 33; ++i) {
            auto& c = *f.clients.emplace_back(std::make_unique<Client>(-1));
            c.set_id(1000 + i);
            c.set_ifid_thread(0);
            c.set_wb_slot(owner.assign_wb_slot(&c));
            auto* op = c.rob().acquire<false>();
            check(op && op->push_arg(Slice(verb)) &&
                  (script ? op->push_arg(Slice("return 7")) && op->push_arg(Slice("0"))
                          : op->push_arg(Slice("missing"))) &&
                  (std::strcmp(verb, "LPOS") || op->push_arg(Slice("x"))), "slow arguments");
            op->spec = spec;
            check(f.loop.owner_late(*op), "slow verb classification");
            op->shard = owner.shards().front()->id();
            if (!std::strcmp(verb, "SORT")) op->mark_local_xshard();
            op->hash = FlatStore::hash_key(op->arg(1));
            op->state.store(OpState::Issued);
            c.rob().publish();
            check(owner.post_task_quiet(0, {&c, 0, op->shard, nullptr}, owner.sig()), "slow post");
        }
        check(f.drain(audit) == prefix + 33 && f.completed == prefix + 33 &&
              f.time == 2 * limit_ns + limit_ns / 32 && owner.task_in_->all_quiesced(),
              "uncontested long suffix fully served");
        for (unsigned i = 0; i < f.clients.size(); ++i) {
            auto& c = *f.clients[i];
            check(c.rob().drain([&](Op& op) {
                check(std::string_view(op.reply.data(), op.reply.size()) == (i < prefix ? "$-1\r\n" : reply),
                      "slow command executed and produced the expected reply");
            }) == 1, "retire one slow-head fixture reply");
            owner.release_wb_slot(c.wb_slot());
        }
    }

    static void mixed_service(bool audit, uint64_t slow_ns) {
        Fixture f(ThreadMode::Fused, 1);
        f.fill(1, true);
        f.fill(63);
        f.fill(1, true);
        f.task_ns = slow_ns;
        f.loop.bind_fused_completion(&f, [](void* context, Client*) {
            auto& fixture = *static_cast<Fixture*>(context);
            fixture.time += fixture.completed++ ? 1000 : fixture.task_ns;
        });
        check(f.drain(audit) == 65 && f.completed == 65 && f.time == slow_ns + 64*1000,
              "uncontested LPOS and GET spans");
        f.info(0, (f.time + 999) / 1000, 4, 0);
        f.retire();
    }

    static void sparse_slow(bool audit) {
        // Each batch averages under 3 us, but the LPOS alone consumes
        // 62.5 us. Neither diluting it nor charging the 31 GETs is correct.
        Fixture f(ThreadMode::Fused, 1, !audit);
        for (unsigned i = 0; i < 16; ++i) {
            f.fill(1, true);
            f.fill(31);
        }
        f.fill(1);
        f.loop.bind_fused_completion(&f, [](void* ptr, Client*) {
            auto& f = *static_cast<Fixture*>(ptr);
            f.time += (++f.completed <= 512 && f.completed % 32 == 1) ? limit_ns / 16 : 1000;
        });
        check(f.drain(audit) == 513 && f.completed == 513 && f.time == limit_ns + 497'000 &&
              f.loop.self_->task_in_->all_quiesced(), "sparse slow time survives mixing");
        f.info(0, 1497, 32, 0);
        f.retire();
    }

    static void dispatch_clocks(bool audit) {
        for (bool slow : {false,true}) {
            Fixture f(ThreadMode::Fused, 1, false);
            f.fill(2 * kGenthreadExBatchOps, slow);
            f.task_ns = cheap_ns;
            // A reading of zero is no reading to offer (RoundHooks::unit_start), and the virtual
            // clock of the fixture begins at zero: let it begin later, as a real one does.
            f.time = limit_ns;
            virtual_samples = 0;
            const auto ran = f.drain(audit);
            const auto& sweep = *f.server->fused_drain_budget(0).sweep;
            const auto batches = slow ? ran : 2u;
            check(ran == 2*kGenthreadExBatchOps && f.completed == ran &&
                  sweep.cost.eligible == ran && sweep.service_ns == ran*cheap_ns,
                  "every eligible completion and exact elapsed service");
            const auto& worker = f.server->reorder_learning()->workers[0];
            // A singleton borrows both service endpoints, so timing every member of a
            // long shape adds no reading. Each selected interior GET adds its two.
            // The drain reads the clock once, before its first unit. That reading
            // starts the first service span, and the end of every unit is the
            // reading that closed its span.
            check(worker.selected == 2 && worker.accepted == (slow ? ran : 2u) &&
                  sweep.service_clocks == 2*batches - 1 &&
                  virtual_samples == 1 + sweep.service_clocks + (slow ? 0 : 4),
                  "shared wall, service and selected member clocks");
            f.info(0,(f.time-limit_ns+999)/1000,batches,0);
            f.retire();
        }
    }

    // How often a whole owner pass reads the clocks. Without a command: when it begins and when
    // its maintenance turn leaves, which is the end of the balancer's span, and the wall clock
    // once. A command adds the start and the end of its unit: the start serves the drain, the
    // slow log and the cost batch, the end the cost batch and the drain, and the wall clock of
    // the first batch serves the pass. The slow log's exact timing of a single command needs one
    // more, before the reply is published.
    // (The same passes on 4df707022a, counted with this check: 4 without a command; 10 with one
    // command or a batch of two when the slow log is on, 8 when it is off; the wall clock twice
    // whenever a batch ran.)
    static void pass_clocks() {
        for (bool timed : {true, false}) {
            Fixture f(ThreadMode::Fused, -1, timed);
            auto* account = f.server->fused_drain_budget(0).load_account();
            check(account && f.loop.slowlog_armed_ == timed, "balancer account, slow log as asked");
            pull::Binding binding(account);
            // No draw among the commands of this check: a selected member has clocks of its own.
            auto& worker = f.server->reorder_learning()->workers[0];
            for (unsigned seed = 0; worker.sampler.before_draw() < 8; ++seed)
                worker.sampler = cost::Sampler(seed);
            f.time = limit_ns;
            f.task_ns = cheap_ns;
            auto pass = [&] {
                virtual_ns = &f.time;
                virtual_samples = wall_samples = 0;
                f.loop.fused_baseline_pass();
                virtual_ns = nullptr;
            };
            pass();  // whatever a new worker owes once
            pass();
            check(virtual_samples == 2 && wall_samples == 1, "an empty pass reads the clock twice");
            f.fill(1);
            pass();
            check(f.completed == 1 && virtual_samples == (timed ? 5u : 4u) && wall_samples == 1,
                  "one command: the start and the end of its unit, and the slow log's end");
            f.fill(2);
            pass();
            check(f.completed == 3 && virtual_samples == 4 && wall_samples == 1,
                  "a batch of two: the start and the end of its unit");
            pass();
            check(virtual_samples == 2 && wall_samples == 1, "and an empty pass again");
            f.retire();
        }
    }

    // Counting alone missed a pass that lent a sample to tasks posted after it was taken.
    // Place two posts in FIFO order around the pass's wall sample, including inside
    // clock_gettime after the value has been fixed. Only posts before the pass can run in it.
    static void clock_order() {
        auto schedule = [](bool audit, unsigned before, unsigned during, unsigned after) {
            Fixture f;
            auto pass = [&] {
                virtual_ns = &f.time;
                wall_samples = 0;
                if (audit) f.loop.fused_baseline_sweep();
                else f.loop.fused_baseline_pass();
                virtual_ns = nullptr;
                check(wall_samples == 1 && !after_wall, "owner sampled the wall clock exactly once");
            };
            pass();
            if (before) f.fill(before);
            if (during) after_wall = [&] { f.fill(during); };
            pass();
            if (after) f.fill(after);
            check(f.completed == before, "no post after a sample used that sample");
            pass();
            check(f.completed == before + during + after, "the following pass took every late post");
            f.retire();
        };
        constexpr unsigned posts = 2;
        for (bool audit : {false, true})
            for (unsigned before = 0; before <= posts; ++before)
                for (unsigned during = 0; during <= posts - before; ++during)
                    schedule(audit, before, during, posts - before - during);
    }

    static void release_defaults() {
        Fixture f;
        Op get;
        check(get.push_arg(Slice("CONFIG")) && get.push_arg(Slice("GET")) &&
              get.push_arg(Slice("fused-drain-budget-us")), "CONFIG GET arguments");
        command_lookup(Slice("CONFIG"))->handler(f.server->shard(0), get);
        check(std::string(get.reply.data(), get.reply.size()) == "*0\r\n", "no drain setting");

        // Use the normal production entry with no budget state supplied by the test.
        // The wall check at 1 ms cannot cut a fast FIFO or train a smaller cap.
        f.info(0, 0, 0, 0);
        f.server->fused_drain_budget(0).sweep->cost = {};
        f.tail_charge = true;
        f.fill(prefix + 1);
        f.task_ns = cheap_ns;
        check(f.drain(false) == prefix + 1 && f.completed == prefix + 1 && f.first_depth == prefix - 31,
              "release defaults drain fast work through the wall check");
        f.info(0, 1004, prefix / 32 + 1, 0);
        f.retire();
    }

    // A heavy command announces every outer entry even when its measured
    // service is cheap, until an examination has not confirmed its class. A slow batch of point reads spends the allowance
    // without announcing a heavy entry. Check delivery, not just attempts.
    static void service_and_wakes() {
        const bool saved = std::exchange(g_ring_epoll_mode, true);
        for (bool heavy : {false, true}) {
            for (bool slow : {false, true}) {
                Ring watching, unrelated;
                Fixture f;
                auto& s = *f.server;
                auto* rows = s.wb_group_thread(0);
                check(rows && watching.init(64) && unrelated.init(64),
                      "policy 2 and eventfd mailboxes");
                s.thread(1).set_ring(&watching);
                s.thread(2).set_ring(&unrelated);
                s.thread(1).arm_blocked();
                s.thread(2).arm_blocked();
                rows[1].watched[0] = 1;
                rows[2].watched[0] = 2;
                wblat::SlowWait interested(rows + 1, s.idle_stats(1), 1), other(rows + 2, s.idle_stats(2), 2);
                auto count = [](Ring& ring) {
                    ring.drain_wake_fd();
                    return ring.for_each_cqe([](io_uring_cqe* event) {
                        check(ur_kind(event->user_data) == UrKind::Wake, "slow entry wake");
                    });
                };
                f.task_ns = slow ? limit_ns / 32 : cheap_ns;
                const unsigned n = slow ? 33 : prefix + 1;
                f.fill(n, heavy);
                check(f.loop.owner_late(f.clients.front()->rob().at(0)) == heavy, "armed wake class");
                const auto ran = f.drain(false);
                check(ran == n && !s.fused_drain_budget(0).hits, "isolated traffic keeps its full visit");
                check(count(watching) == (heavy ? std::min<unsigned>(ran, cost::recovery) : 0) && !count(unrelated),
                      "only heavy entries wake the subscriber to this owner");
                s.thread(1).clear_blocked();
                s.thread(2).clear_blocked();
                f.retire();
            }
        }
        g_ring_epoll_mode = saved;
    }

    static void shard_drain() {
        Fixture f;
        auto& s = *f.server;
        f.loop.lb_controller_armed_ = true;
        f.fill(prefix + 1);
        f.task_ns = cheap_ns;
        s.lb_coordinator_ = 1;
        s.lb_start_shard_drain();
        for (auto tid : s.placement().ifid_threads()) s.lb_ack(tid);
        check(s.lb_begin_ex_drain(), "all producers acknowledged before the shard drain");
        f.tail_charge = true;
        f.server->fused_drain_budget(0).sweep->cost.seed(1, kGenthreadExBatchOps *
            (limit_ns / ((prefix + 1) * kGenthreadExBatchOps)));
        check(f.drain(true) == prefix && s.fused_drain_budget(0).hits == 1,
              "unmasked shard drain yielded to control at measured stretch");
        check(!f.loop.lb_control_pass() && !s.lb_acked(0),
              "no executor acknowledgement with an old-route suffix");
        check(f.drain(true) == 1 && f.completed == prefix + 1, "next shard drain completes the suffix");
        check(f.loop.lb_control_pass() && s.lb_acked(0),
              "executor acknowledges after the last old-route task");
        f.retire();
    }

    template <bool Private>
    static void executor(bool unmasked) {
        {
            Fixture f(ThreadMode::Fused, 1);
            f.fill(65, true);
            check(f.drain<Private>(unmasked) == 65 && f.completed == 65 && f.first_depth == 64,
                  "long heads run alone");
            check(f.loop.self_->sig().ops == 65, "owner task accounting");
            f.info(0, 130000, 65, 0);
            f.retire();

            auto& other = f.server->fused_drain_budget(7);
            check(!other.sweep->active && !other.batches, "independent worker state");
            other.hits = 3;
            other.batches = 7;
            other.capped_batches = 2;
            other.max_us = 65'001;
            f.info(3, 130000, 72, 2);
        }
        {
            Fixture f;
            f.task_ns = cheap_ns;
            f.fill(65);
            check(f.drain<Private>(unmasked) == 65 && f.completed == 65 && f.first_depth == 33,
                  "ordinary traffic drains two full batches plus a tail");
            f.info(0, 204, 3, 0);
            f.retire();
        }
        {
            Fixture f;
            f.task_ns = 100'000;
            f.fill(65);
            auto& budget = f.server->fused_drain_budget(0);
            f.loop.self_->stop_flag().store(true);
            check(f.drain<Private>(unmasked) == 32 && f.first_depth == 33,
                  "measured GET stretch yields to control");
            f.info(1, 3200, 1, 1);
            f.loop.self_->stop_flag().store(false);
            f.task_ns = cheap_ns;
            check(f.drain<Private>(false) == 33 && !budget.sweep->active, "resume the uncollected suffix");
            f.retire();
        }
    }
    static void same_connection(bool unmasked) {
        Fixture f(ThreadMode::Fused, 1);
        f.fill(31);
        f.loop.self_->stop_flag().store(true);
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
        unsigned reply = 0;
        for (unsigned i = 0; i < 2; ++i) {
            if (i) { f.task_ns = cheap_ns; f.loop.self_->stop_flag().store(false); }
            check(f.drain(unmasked && i == 0) == (i ? 3u : 32u),
                  "first SET in a slow batch, fast suffix on the next turn");
            check(client.rob().drain([&](Op& op) {
                std::string wire(op.reply.data(), op.reply.size());
                if (op.reply_code_) {
                    char buffer[64];
                    wire.append(buffer, format_reply_code(buffer, op.reply_code_, op.reply_ival_));
                }
                check(reply < 4 && wire == expected[reply++], "read-your-own-writes across budget exits");
            }) == (i ? 3u : 1u), "retire only the completed prefix");
        }
        check(reply == 4 && client.rob().quiesced() && f.server->fused_drain_budget(0).hits == 1,
              "a slow first batch cuts once, cheap operations cannot cut again");
        f.retire();
    }
    static void run() {
        check(command_registry_init(false), "command registry");
        pass_clocks();
        clock_order();
        workloads();
#if !TOMO_STRICT_BUILD
        unsigned pending = 0;
        for (bool audit : {false, true}) {
            pending += deep_pipeline(8, 8, 32, audit);
            pending += deep_pipeline(8, 32, 32, audit);
            pending += deep_pipeline(16, 32, 8, audit);
        }
        check(!pending, "fast fragments must finish beyond 2 ms");
#endif
        for (bool audit : {false, true}) {
            for (bool cheap : {false, true}) {
                for (unsigned mode : {0u, 1u, 2u}) {
                    hot_hash<false>(audit, 100, mode == 1, mode == 2, cheap, false);
                    hot_hash<true>(audit, 100, mode == 1, mode == 2, cheap, false);
                }
                hot_hash<false>(audit, 512, false, false, cheap, false);
                hot_hash<true>(audit, 512, false, false, cheap, false);
            }
        }
        release_defaults();
        scatter_heads();
        for (bool audit : {false, true}) {
            dispatch_clocks(audit);
            sparse_slow(audit);
            mixed_service(audit, limit_ns - 1);
            mixed_service(audit, limit_ns);
            slow_head("LPOS", "$-1\r\n", audit);
            slow_head("BITCOUNT", ":0\r\n", audit);
            slow_head("SORT", "*0\r\n", audit);
            std::thread(slow_head, "EVAL", ":7\r\n", audit).join();
        }
        service_and_wakes();
        shard_drain();
        for (bool unmasked : {false, true}) {
            for (bool during : {false, true}) {
                control_cut<false>(unmasked, during);
                control_cut<true>(unmasked, during);
            }
            ordinary_order<false>(unmasked);
            ordinary_order<true>(unmasked);
            for (auto duration : {limit_ns - 1, limit_ns, 380 * limit_ns}) {
                slow_tail<false>(unmasked, duration);
                slow_tail<true>(unmasked, duration);
            }
            interrupted<false>(unmasked);
            interrupted<true>(unmasked);
            executor<false>(unmasked);
            executor<true>(unmasked);
            same_connection(unmasked);
            atomic_cut<false>(unmasked);
            atomic_cut<true>(unmasked);
#if !TOMO_STRICT_BUILD
            non_atomic_cut<false>(unmasked);
            non_atomic_cut<true>(unmasked);
#endif
        }
    }
};

struct CoreConcurrencyTest {
    // Stop with an old-route suffix, then let the same worker run its IO
    // tail while the coordinator is unavailable. A live plan must survive.
    static void service_and_timeout(bool slow) {
        using Test = FusedDrainTest;
        auto check = Test::check;
        Test::Fixture f;
        auto& s = *f.server;
        IoLoop io;
        io.srv_ = &s;
        io.self_ = f.loop.self_;
        io.fused_executor_ = &f.loop;
        io.lb_controller_armed_ = f.loop.lb_controller_armed_ = true;
        const auto sid = static_cast<uint32_t>(io.self_->shards().front()->id());
        const unsigned prefix = slow ? 32 : Test::prefix;
        f.tail_charge = !slow;
        f.task_ns = Test::limit_ns / prefix;
        f.fill(prefix + 1);
        s.lb_coordinator_ = 1;
        s.lb_epoch_.store(1);
        s.lb_shard_moves_ = {{sid, 0, 1, 1, 0}};
        s.lb_deadline_ns_.store(now_ns() + LbAutotune::kMoveTimeoutNs);
        s.lb_start_shard_drain();
        for (auto tid : s.placement().ifid_threads()) s.lb_ack(tid);
        check(!s.held_owners() && s.lb_begin_ex_drain(), "ordinary shard move armed");
        io.lb_pass_begin();

        s.fused_drain_budget(0).sweep->cost.seed(1, kGenthreadExBatchOps *
            (Test::limit_ns / ((prefix + 1) * kGenthreadExBatchOps)));
        check(io.lb_pause_id_ == UINT64_MAX && f.drain(true) == prefix &&
              s.fused_drain_budget(0).hits == 1 && !f.loop.lb_control_pass() &&
              !s.lb_acked(0), "measured stretch withholds the old-route ACK");
        check(io.lb_control_pass() && s.lb_stage() == LbStage::ExDrain, "live drain preserved");
        s.lb_deadline_ns_.store(now_ns() - 1);
        check(io.lb_control_pass() && s.lb_stage() == LbStage::Idle &&
              s.lb_policy_->stall.shard_timeouts == 1 && !s.lb_bucket_moves() &&
              s.worker_of_shard(sid) == 0, "peer refuses the expired plan without moving work");
        io.lb_pass_begin();
        check(!io.lb_pause_id_ && f.drain(false) == 1, "resume parse and finish old-route suffix");
        f.retire();
    }

#if !TOMO_STRICT_BUILD
    // Reproduce the fused one-wave windows with real parsing, PLACE, writer
    // refusal and EXEC. A virtual slow tail stands in for the blocking SORT.
    enum Schedule { ParkSet, ParkMset, ThreeParty };
    static void onewave(Schedule schedule, unsigned other, bool atomic) {
        using Test = FusedDrainTest;
        auto check = Test::check;
        Test::Fixture f(ThreadMode::Fused, atomic);
        Server& server = *f.server;
        std::string error;
        check(acl_initialize(server, server.cfg(), error), "one-wave ACL");
        // Cache insertion invalidates the current F1 dispatch pass. Establish
        // the script before the frozen tail so PLACE can publish on this pass.
        const std::string script = "redis.call('SET',KEYS[1],ARGV[1]) "
                                   "redis.call('SET',KEYS[2],ARGV[1]) return ARGV[1]";
        Op load;
        for (auto arg : {Slice("SCRIPT"), Slice("LOAD"), Slice(script)})
            check(load.push_arg(arg), "cache arguments");
        load.spec = command_lookup(load.cmd_name());
        load.spec->handler(server.shard(0), load);
        check(std::string_view(load.reply.data(),load.reply.size()).starts_with("$40\r\n"),
              "one-wave script loaded");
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
            send(u, 0, 102, "EVAL \"" + script + "\" 2 " + a + " " + b + " u\r\n");
            turn(other);
            if (three) send(w, 0, 103, "SET " + busy + " w\r\n");
            f.time += 380 * Test::limit_ns;
        }, false, [&] { return f.time; }) == 1 && !budget.hits, "one-wave frozen SORT prefix");
        check(server.script_claim_first_stat(0) == 1 && Test::contenders_ready(owner),
              "contenders posted behind SORT");
        const auto writers = server.txn_counter(TxnCounter::WriterWaits);
        const auto places = server.txn_counter(TxnCounter::PlaceWaits);
        turn(7);
        if (schedule != ParkMset)
            check(server.txn_counter(TxnCounter::WriterWaits) > writers ||
                  (three && server.txn_counter(TxnCounter::PlaceWaits) > places),
                  "one-wave claim actually refused work");
        // S2 isolates the mandatory EVAL. The first refusal closes the
        // inbox after the next unit, keeping any third participant for retry.
        check(budget.batches == 3 && !budget.capped_batches,
              "one frozen tail, standalone EVAL and one contender unit");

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
            // The two simulated IO workers share one thread-local retry signal. Bind the lane taking its turn.
            for (unsigned i = 0; i < 2; ++i) {
                multi_bind_retry_lane(server, i);
                multi_owner_pass_entry(ios[i]);
            }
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
        acl_shutdown();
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
#endif
};
}  // namespace tomo

int main() {
    tomo::FusedDrainTest::run();
    for (bool slow : {false, true}) tomo::CoreConcurrencyTest::service_and_timeout(slow);
#if !TOMO_STRICT_BUILD
    tomo::CoreConcurrencyTest::run();
#endif
    std::puts("PASS fused drain: FIFO, rotation, reflag/refill/race, finite visits, measured cuts, RYOW, release defaults, INFO");
}
