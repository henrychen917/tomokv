// Claim schedules on the shipped engine: the real RESP parser, IO retry lane and fused owner passes
// of three workers, stepped by one thread under a virtual clock. No socket, worker or sleep.
//
// An action is one parse of a connection, one owner pass, one IO retry-lane pass or the turn of one
// connection in an owner's poll of parked commands: whatever another worker does can fall between two such
// turns. A row runs a schedule of actions, then fair rounds. It fails on a stall (a connection still owes replies after
// kFairRounds), a wrong reply or final value, or a nonzero atomic_txn_order_violations. A pressure
// row repeats one fair cycle instead, and fails when its unit does not answer.
//
//   v13-claims-unit list
//   v13-claims-unit all [seeds]                every row
//   v13-claims-unit drain-boundary            parked writes inside a singleton EXEC
//   v13-claims-unit <row> [seeds]              the row's directed schedule, then seeded ones
//   v13-claims-unit pressure[-<unit>] [cycles]
//   v13-claims-unit <row> replay <a,b,c,...>   one schedule, printed step by step
//   v13-claims-unit cost [commands]            user instructions of a write with no unit about
//   v13-claims-unit rl ...                     any of these with read-local and reorder on
//
// The controls compile this file against a copy of src/ with one rule removed
// (tests/v13_claims_fixture.mk).
#include "src/cmd/xshard.cc"
#include "tests/fixed_window.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <linux/perf_event.h>
#include <memory>
#include <sched.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <vector>

static uint64_t virtual_ns = 1'000'000'000'000ull;
extern "C" int __real_clock_gettime(clockid_t, timespec*);
extern "C" int __wrap_clock_gettime(clockid_t id, timespec* ts) {
    if (id != CLOCK_MONOTONIC && id != CLOCK_REALTIME) return __real_clock_gettime(id, ts);
    const uint64_t t = ++virtual_ns + (id == CLOCK_REALTIME ? 1'700'000'000'000'000'000ull : 0);
    ts->tv_sec = t / 1'000'000'000;
    ts->tv_nsec = t % 1'000'000'000;
    return 0;
}

namespace tomo {
struct CoreConcurrencyTest {
    static constexpr unsigned kOwners = 3;  // lo 0, mid 1, hi 2, as in tests/claimlive_model.py
    static constexpr unsigned kFairRounds = 400;
    static inline CoreConcurrencyTest* current = nullptr;
    static inline std::string context;  // the running row and schedule, printed with a failure
    static inline bool local_reorder = false;  // --read-local 1 --reorder 1
    static void require(bool ok, const std::string& why) {
        if (ok) return;
        std::fflush(stdout);
        std::fprintf(stderr, "FAIL: %s\n  %s\n", why.c_str(), context.c_str());
        if (current)
            for (const auto& reply : current->log) std::fprintf(stderr, "  %s\n", reply.c_str());
        std::_Exit(1);
    }

    Server server;
    std::unique_ptr<FusedExLoop[]> loops{new FusedExLoop[kOwners]};
    std::unique_ptr<IoLoop[]> ios{new IoLoop[kOwners]};
    uint64_t next_id = 100;
    unsigned next_key = 0;

    CoreConcurrencyTest() {
        current = this;
        cpu_set_t cpus;
        CPU_ZERO(&cpus);
        require(sched_getaffinity(0, sizeof(cpus), &cpus) == 0, "affinity");
        std::string domain;
        unsigned count = 0;
        for (int cpu = 0; cpu < CPU_SETSIZE && count < kOwners; ++cpu)
            if (CPU_ISSET(cpu, &cpus)) domain += (count++ ? "+" : "") + std::to_string(cpu);
        require(count == kOwners && server.topo_.declare(domain.c_str()) &&
                    server.placement_.build_fused(server.topo_, nullptr),
                "three fused workers");
        Config cfg;
        cfg.thread_mode = ThreadMode::Fused;
        cfg.databases = 1;
        cfg.shards = 16;
        cfg.atomic = 1;
        cfg.read_local = local_reorder;
        cfg.reorder = local_reorder;
        cfg.strict_order = kStrictBuild;
        cfg.key_lb = cfg.client_lb = 0;
        cfg.enable_debug_command = DebugCommandMode::Yes;
        cfg.save.clear();
        require(server.init(cfg), "server");
        fixed_window(server);
        command_bind_server(&server);
        std::string error;
        require(acl_initialize(server, cfg, error), "ACL");
        for (unsigned i = 0; i < kOwners; ++i) {
            auto& thread = server.thread(i);
            require(thread.init_task_inbox_local_fused(task_lane_slots(kOwners, cfg.shards)) &&
                        loops[i].init(&server, &thread),
                    "owner");
            loops[i].activate_fused();
            loops[i].bind_fused_completion(nullptr, [](void*, Client*) {});
            loops[i].refresh_live_config();
            ios[i].srv_ = &server;
            ios[i].self_ = &thread;
#ifdef TOMO_MDBQSBR_TEST
            // This fixture bypasses IoLoop::init. The instrumented parser
            // needs its boot selection even in a strict-only build.
            ios[i].strict_order_ = server.cfg().strict_order != 0;
#endif
            require(ios[i].strict_order_ == kStrictBuild, "parser matches the owner engine");
            thread.bind_io_context(&ios[i]);  // for the pump of a save
            ios[i].fused_executor_ = &loops[i];
            ios[i].refresh_notify_config();
        }
#if TOMO_STRICT_BUILD
        // S2 can refresh the S1 reference from MemberSample::charge while
        // a read still owns strict TLS. Force that nesting on every row.
        {
            Op read;
            read.reset();
            read.spec = command_lookup(Slice("GET"));
            require(read.spec && (read.spec->flags & CmdFlags::Readonly), "read context armed");
            order::ExecutionScope caller(1, &read);
            loops[1].round_probe().measure(1);
            require(order::current_op == &read && order::current_owner == 1,
                    "private GET restored the strict reader");
        }
#endif
        for (unsigned i = 0; local_reorder && i < kOwners; ++i) {  // as r7_run_loop on role entry
            server.thread(i).publish_read_local_quiescent(server.read_local_epoch());
            server.thread(i).set_read_local_lane_active(true);
            loops[i].bind_read_local_demotion(
                &ios[i], [](void* io, Client* client, const uint64_t* ids,
                            const ReadLocalFallbackReason* reasons, uint32_t n, uint32_t& demoted) {
                    return static_cast<IoLoop*>(io)->r7_fused_demote_local_read_batch(
                        client, ids, reasons, n, demoted);
                });
        }
    }

    uint64_t counter(TxnCounter which) const { return server.txn_counter(which); }

    int32_t shard(const std::string& key) {
        return server.router().shard_of(FlatStore::hash_key(Slice(key.data(), key.size())));
    }
    // A fresh key whose shard belongs to `owner`.
    std::string key(unsigned owner, const char* name) {
        for (;;) {
            std::string k = std::string(name) + ":" + std::to_string(next_key++);
            const auto hash = FlatStore::hash_key(Slice(k.data(), k.size()));
            if (server.worker_of_shard(server.router().shard_of(hash)) == owner) return k;
        }
    }

    static std::string frame(const std::vector<std::string>& args) {
        std::string out = "*" + std::to_string(args.size()) + "\r\n";
        for (const auto& a : args) out += "$" + std::to_string(a.size()) + "\r\n" + a + "\r\n";
        return out;
    }

    // One client: it sends chunk n once every reply of the chunks before it has arrived.
    struct Conn {
        std::string name;
        unsigned io;
        Client c{-1};
        std::vector<std::pair<std::string, unsigned>> chunks;  // wire bytes, replies it earns
        size_t sent = 0;
        unsigned owed = 0;
        bool logged = false;  // its first command is a write whose reply waits for the log
        std::vector<std::string> replies;
        bool done() const { return sent == chunks.size() && !owed; }
        Conn& send(const std::vector<std::vector<std::string>>& commands) {
            std::string wire;
            for (const auto& command : commands) wire += frame(command);
            chunks.emplace_back(wire, unsigned(commands.size()));
            return *this;
        }
        const std::string& last() const { return replies.back(); }
    };

    std::vector<std::unique_ptr<Conn>> conns;
    std::vector<std::string> log;  // every reply, in arrival order

    Conn& connect(const char* name, unsigned io) {
        auto conn = std::make_unique<Conn>();
        conn->name = name;
        conn->io = io;
        conn->c.set_id(next_id++);
        conn->c.set_ifid_thread(io);
        conn->c.set_wb_slot(ios[io].self_->assign_wb_slot(&conn->c));
        ios[io].self_->clients().push_back(&conn->c);
        conns.push_back(std::move(conn));
        return *conns.back();
    }

    void parse(Conn& conn) {
        auto& c = conn.c;
        auto& io = ios[conn.io];
        if (!conn.owed && conn.sent < conn.chunks.size()) {
            const auto& [wire, replies] = conn.chunks[conn.sent++];
            if (c.rob().quiesced()) c.reset_rbuf_at_quiescence();
            require(c.rlen() + wire.size() <= c.rcap(), "chunk fits the receive buffer");
            std::memcpy(c.rbuf() + c.rlen(), wire.data(), wire.size());
            c.commit_read(wire.size());
            conn.owed = replies;
        }
        const auto run = [&](Client* client) {
            if (local_reorder)
                io.template r7_parse_entry<false, kGenthreadIfidBatchOps>(client);
            else
                io.template parse_entry<false, kGenthreadIfidBatchOps>(client);
        };
        if (!io.capacity_waiters_.empty()) io.capacity_wait_retry(run);
        if (c.scatter_barrier() && c.rob().quiesced()) c.barrier_release_quiesced();
        if (c.atomic_backpressure()) script_window_resume(server, io.scatter_pool_, conn.io, c);
        if (!c.scatter_barrier() && !c.parse_backpressure() && c.has_input()) run(&c);
    }

    void retire(Conn& conn) {
        auto& c = conn.c;
        auto& io = ios[conn.io];
        auto& rob = c.rob();
#if TOMO_STRICT_BUILD
        const auto saved = rob_drain_cut;
        rob_drain_cut = {&rob, io.strict_retire_limit(c)};
#endif
        bool retired = false;
        rob.drain([&](Op& op) {
            if (op.has_multi_state())
                multi_retire_entry(io, c, op);
            else if (op.has_scatter_state())
                xshard_retire(server, *io.self_, io.ring_, c, op, io.scatter_pool_, conn.io, nullptr,
                              nullptr, nullptr);
            if (op.reply_code_) op_materialise_code(op);
            std::string reply;
            if (op.direct_len) reply.append(op.direct, op.direct_len);
            reply.append(op.reply.data(), op.reply.size());
            std::string shown = conn.name + " <- ";
            for (const char ch : reply) shown += ch == '\r' ? "" : ch == '\n' ? " " : std::string(1, ch);
            log.push_back(shown);
            conn.replies.push_back(std::move(reply));
            require(conn.owed-- > 0, conn.name + " received an unexpected reply");
            retired = true;
        });
        // As in wb.h: only a command that retires gives a read hold back.
        if (retired && rob.plain_hold().live())
            io.scatter_pool_.plain_hold_retire(server, rob.plain_hold(), rob.flush_id(),
                                               rob.quiesced(), conn.io);
#if TOMO_STRICT_BUILD
        rob_drain_cut = saved;
        order::wake_retired(server.strict_iop(), c, conn.io);
#endif
        if (rob.quiesced()) c.barrier_release_quiesced();
    }

    void pass(unsigned owner) {
        if (!local_reorder) return (void)loops[owner].fused_baseline_pass();
        loops[owner].r7_fused_baseline_pass();
        loops[owner].held_owner_service();  // as r7_run_loop does behind every pass
    }

    // Start at the gap after two pre-dispatch parks and before a fresh EXEC.
    // A boundary note makes this owner retry all markless fragments inside
    // execute(), before the next pass's ordinary retry poll.
    void drain_boundary() {
        const auto a = key(0, "a"), b = key(1, "b"), c = key(0, "c"), d = key(1, "d");
        const auto counter = key(0, "counter");
        auto& first = connect("A", 2).send({{"MSET", a, "x", b, "x"}});
        auto& second = connect("B", 2).send({{"MSET", c, "y", d, "y"}});
        parse(first);
        parse(second);
        pass(1);
        auto& loop = loops[0];
        require(server.thread(0).drain_tasks([&](const Task& task) {
            require(txn_task_markless(task) && !task.cost_resumed(), "unstarted blind write");
            loop.park_atomic_task(task);
        }) == 2 && loop.atomic_deferred_.size() == 2, "two parked fragments");
        auto& txn = connect("T", 2).send({{"MULTI"}, {"INCR", counter}, {"EXEC"}});
        parse(txn);
        auto& shard = server.shard(server.router().shard_of(FlatStore::hash_key(Slice(counter))));
        shard.note_txn_boundary(Shard::TxnBlindNote);
        auto& sweep = *server.fused_drain_budget(0).sweep;
        auto& worker = server.reorder_learning()->workers[0];
        const auto starts = worker.starts, eligible = sweep.cost.eligible, excluded = sweep.excluded;
        const auto n = local_reorder ? loop.r7_drain_tasks<>() : loop.drain_tasks<>();
        require(n == 1 && loop.atomic_deferred_.empty() && worker.starts == starts + 3,
                "one EXEC drained both first starts");
        require(sweep.cost.eligible == eligible + 1 && sweep.excluded == excluded + 1,
                "the EXEC, which is timed, tells what a command costs here, and its forced work does not");
        require(fair() && first.last() == "+OK\r\n" && second.last() == "+OK\r\n" &&
                    txn.last() == "*1\r\n:1\r\n", "two writes and one increment complete");
        require(ask({"MGET", a, b, c, d, counter}) ==
                    "*5\r\n$1\r\nx\r\n$1\r\nx\r\n$1\r\ny\r\n$1\r\ny\r\n$1\r\n1\r\n",
                "both halves of each write and exactly one increment");
        close_all();
        std::puts("PASS drain-boundary");
    }

    // A save on the stack of one IO, as in SnapshotManager::drain_atomic_groups. It holds back every
    // retry and waits until no unit is half applied. Its IO only pumps then: it parses, serves and
    // retries nothing. CONFIG SET appendonly raises the same barrier for the same wait (`parked`,
    // ConfigCut), but no owner hears of a save, and the IO of nobody stops.
    enum class Save { None, Due, Drains } save = Save::None;
    unsigned save_io = 0;
    bool parked = false;
    uint64_t save_waits = 0;
    void save_step() {
        const auto drains = [&](bool on) {
            server.set_snapshot_atomic_barrier(on);
            for (unsigned i = 0; !parked && i < kOwners; ++i) {  // every owner is ready and waits for the cut
                if (on) loops[i].fused_snapshot_start(&server.snapshot());
                loops[i].snapshot_owner_state_ = on ? ExLoop::SnapshotOwnerState::Prepared
                                                    : ExLoop::SnapshotOwnerState::None;
            }
            save = on ? Save::Drains : Save::None;
        };
        if (save == Save::Due) drains(true);
        if (save == Save::Drains && server.atomic_apply_inflight()) {
            ++save_waits;
            if (!parked) {
                xshard_flush_snapshot_progress(server, server.thread(save_io));
                pass(save_io);
            }
        }
        if (save == Save::Drains && !server.atomic_apply_inflight()) drains(false);
    }
    bool busy(unsigned io) const { return save == Save::Drains && io == save_io && !parked; }
    // The first log rewrite holds the replies of writes until its save is over.
    bool held(const Conn& conn) const { return conn.logged && save != Save::None; }

    // As ExLoop::poll_atomic_deferred, which goes on with the next connection.
    static void turn(auto& loop) {
        if constexpr (requires(uint32_t work) { loop.template parked_turn<false>(work); }) {  // not in CLAIMBASE
            if (loop.atomic_deferred_.empty() || !loop.atomic_deferred_.begin_poll()) return;
            uint32_t work = 0;
            loop.template parked_turn<false>(work);
            loop.atomic_deferred_.end_poll();
            loop.flush_xshard_commits();
        }
    }

    unsigned actions() const { return conns.size() + 3 * kOwners + (save != Save::None); }
    std::string action_name(unsigned a) const {
        if (a < conns.size()) return "parse " + conns[a]->name;
        a -= conns.size();
        if (a >= 3 * kOwners) return "save on IO " + std::to_string(save_io);
        const char* const names[] = {"owner pass ", "IO retry lane ", "one turn of parked commands "};
        return names[a / kOwners] + std::to_string(a % kOwners);
    }
    void act(unsigned a) {
        virtual_ns += 1000;
        if (a < conns.size()) {
            if (!busy(conns[a]->io)) parse(*conns[a]);
        } else if ((a -= conns.size()) < kOwners) {
            pass(a);
        } else if ((a -= kOwners) >= 2 * kOwners) {
            save_step();
        } else if (a >= kOwners) {
            turn(loops[a - kOwners]);
        } else if (!busy(a)) {
            multi_owner_pass_entry_impl<false>(ios[a]);
            multi_owner_reap_entry(ios[a]);
            multi_barrier_pass(ios[a]);
        }
        for (auto& conn : conns)
            if (!busy(conn->io) && !held(*conn)) retire(*conn);
    }
    bool settled() const {
        for (const auto& conn : conns)
            if (!conn->done()) return false;
        return save == Save::None;
    }
    bool fair(unsigned rounds = kFairRounds) {
        for (unsigned round = 0; round < rounds && !settled(); ++round) {
            for (unsigned a = 0; a < actions(); ++a) act(a);
            virtual_ns += 1000000;  // no unit waits for a time, but ages differ
        }
        return settled();
    }

    // A connection whose WATCH has been answered: whatever the row does next races its EXEC.
    Conn& watched(const char* name, unsigned io, const std::string& key) {
        auto& conn = connect(name, io).send({{"WATCH", key}});
        require(fair() && conn.last() == "+OK\r\n", "WATCH registers");
        return conn;
    }

    // One reply through a fresh connection, for final values.
    std::string ask(const std::vector<std::string>& command) {
        std::vector<std::unique_ptr<Conn>> saved;
        saved.swap(conns);
        connect("check", 0).send({command});
        require(fair(), "checker completes");
        const std::string reply = conns.back()->last();
        close_all();
        conns.swap(saved);
        return reply;
    }
    bool drained() {
        if (server.atomic_inflight() || server.atomic_apply_inflight() ||
            server.atomic_read_floor() != UINT64_MAX) return false;
        for (unsigned sid = 0; sid < server.nshards(); ++sid)
            if (server.shard(sid).has_watches() || server.shard(sid).store().atomic_pending_entries())
                return false;
        return true;
    }
    // Close every connection and let the owners' ordinary cleanup retire what the row left.
    void close_all() {
        for (auto& conn : conns) {
            auto& io = ios[conn->io];
            multi_close_entry(io, conn->c);
            io.capacity_wait_forget(&conn->c);
            if (conn->c.in_active()) io.active_.erase(&conn->c);
        }
        for (unsigned round = 0; round < 64 && (round < 2 || !drained()); ++round) {
            virtual_ns += 1'000'000;
            for (unsigned i = 0; i < kOwners; ++i) {
                multi_owner_pass_entry_impl<false>(ios[i]);
                multi_owner_reap_entry(ios[i]);
                ios[i].scatter_pool_.refresh_snapshot_floor(server, i);
                ios[i].scatter_pool_.reap_deferred(UINT32_MAX);
                pass(i);
                for (unsigned sid = 0; sid < server.nshards(); ++sid)
                    if (server.worker_of_shard(sid) == i)
                        xshard_cleanup_shard_at(server.shard(sid), server.atomic_read_floor(),
                                                server.atomic_snapshot(), 256);
            }
        }
        require(drained(), "no claim, mark, WATCH entry, record or credit survives the row");
        for (auto& conn : conns) {
            ios[conn->io].self_->release_wb_slot(conn->c.wb_slot());
            std::erase(ios[conn->io].self_->clients(), &conn->c);
        }
        conns.clear();
    }

    void print_stall() {
        for (const auto& conn : conns)
            std::printf("  %-3s owes %u replies, sent %zu/%zu, ROB [%llu,%llu) barrier=%d\n",
                        conn->name.c_str(), conn->owed, conn->sent, conn->chunks.size(),
                        (unsigned long long)conn->c.rob().flush_id(),
                        (unsigned long long)conn->c.rob().dispatch_id(), conn->c.scatter_barrier());
    }
};
}  // namespace tomo

using Engine = tomo::CoreConcurrencyTest;
using tomo::TxnCounter;

namespace {
constexpr unsigned lo = 0, mid = 1, hi = 2;
const char* const kScript =
    "redis.call('SET',KEYS[1],ARGV[1]) redis.call('SET',KEYS[2],ARGV[1]) return 'OK'";

using Schedule = std::vector<unsigned>;
using Commands = std::vector<std::vector<std::string>>;
struct Row {
    const char* name;
    const char* what;
    Schedule directed;  // the shortest schedule on which a control of this row fails
    std::function<std::function<void(Engine&)>(Engine&)> setup;  // connects; returns the oracle
};

std::string bulk(const std::string& v) {
    return "$" + std::to_string(v.size()) + "\r\n" + v + "\r\n";
}

// The claim units of the E.X04 rows, each writing (or moving) both keys.
struct Unit {
    const char* name;
    std::function<Commands(const std::string&, const std::string&)> commands;
};
const std::vector<Unit> units = {
    {"msetnx", [](auto& a, auto& b) -> Commands { return {{"MSETNX", a, "u", b, "u"}}; }},
    {"rename", [](auto& a, auto& b) -> Commands { return {{"RENAME", a, b}}; }},
    {"copy", [](auto& a, auto& b) -> Commands { return {{"COPY", a, b, "REPLACE"}}; }},
    {"exec", [](auto& a, auto& b) -> Commands {
         return {{"MULTI"}, {"SET", a, "u"}, {"SET", b, "u"}, {"EXEC"}};
     }},
    {"script", [](auto& a, auto& b) -> Commands { return {{"EVAL", kScript, "2", a, b, "u"}}; }},
    {"del", [](auto& a, auto& b) -> Commands { return {{"DEL", a, b}}; }},
};

bool same(const std::string& reply) {  // two equal values, or none
    const auto body = reply.substr(std::min<size_t>(4, reply.size()));  // after *2\r\n
    return reply.compare(0, 4, "*2\r\n") == 0 &&
           body.substr(0, body.size() / 2) == body.substr(body.size() / 2);
}

// One unit beside pipelined blind writes of the same two keys. Every command that changes the pair
// leaves one tag in both, so every read of the pair sees one tag, whichever of the writes met a
// refused unit and took claims (E.X04).
std::function<void(Engine&)> pair(Engine& e, const Unit& unit) {
    const auto a = e.key(hi, "a"), b = e.key(lo, "b");
    e.connect("U", mid).send(unit.commands(a, b));
    e.connect("W1", lo).send({{"MSET", a, "p", b, "p"}, {"MSET", b, "q", a, "q"}})
        .send({{"MSET", a, "r", b, "r"}});
    e.connect("W2", hi).send({{"MSET", b, "s", a, "s"}, {"UNLINK", a, b}, {"MSET", a, "t", b, "t"}});
    e.connect("R", mid).send({{"MGET", a, b}}).send({{"MGET", b, a}}).send({{"MGET", a, b}});
    return [a, b](Engine& e) {
        for (const auto& reply : e.conns[3]->replies) e.require(same(reply), "no read is torn");
        e.require(same(e.ask({"MGET", a, b})), "one command wrote both final values");
    };
}

// FLUSH keeps new units out until it is done, and it is done once every read from before its ticket
// is. So nothing that such a read needs may wait at that door. R's script is refused there.
std::function<void(Engine&)> flush(Engine& e, const std::vector<std::string>& command) {
    const auto a = e.key(lo, "a"), b = e.key(mid, "b"), c = e.key(hi, "c");
    const std::vector<std::string> script = {
        "EVAL_RO", "return{redis.call('GET',KEYS[1]),redis.call('GET',KEYS[2])}", "2", a, b};
    e.connect("W", lo).send({{"MSET", a, "w", b, "w"}});
    e.connect("F", mid).send({command});
    e.connect("R", hi).send({script}).send({{"GET", c}, {"MGET", b, a}, script});
    e.connect("U", mid).send({{"MSETNX", a, "u", b, "u"}});
    e.connect("V", hi).send({{"MULTI"}, {"SET", b, "v"}, {"SET", a, "v"}, {"EXEC"}});
    return [a, b](Engine& e) {
        e.require(e.conns[1]->last() == "+OK\r\n", "FLUSH answers");
        const auto& reads = e.conns[2]->replies;
        for (const unsigned at : {0, 2, 3}) e.require(same(reads[at]), "no read is torn");
        e.require(same(e.ask({"MGET", a, b})), "a unit survives FLUSH whole or not at all");
    };
}

// The same FLUSH beside reads that have been executed but cannot retire: a unit in front of them in
// their pipeline waits for its turn, and that may be the turn after the FLUSH.
std::function<void(Engine&)> flush_pipelined(Engine& e) {
    const auto a = e.key(lo, "a"), b = e.key(mid, "b"), c = e.key(hi, "c");
    e.connect("W", lo).send({{"MSET", a, "w", b, "w"}});
    e.connect("F", mid).send({{"FLUSHALL"}});
    e.connect("P", hi).send({{"MSETNX", a, "p", b, "p"}, {"GET", c}, {"MGET", a, b}});
    e.connect("S", mid).send({{"EVAL", kScript, "2", a, b, "s"}, {"GET", c}});
    e.connect("X", hi).send({{"MULTI"}, {"GET", a}, {"GET", b}, {"EXEC"}})
        .send({{"MULTI"}, {"MGET", a, b}, {"SET", c, "x"}, {"EXEC"}});
    return [a, b](Engine& e) {
        e.require(e.conns[1]->last() == "+OK\r\n", "FLUSH answers");
        e.require(same(e.conns[2]->last()) && same(e.conns[4]->replies[3]), "no read is torn");
        e.require(same(e.ask({"MGET", a, b})), "a unit survives FLUSH whole or not at all");
    };
}

// A save waits until the FLUSH is done, and the FLUSH until every read from before its ticket is.
// So no such read may need anything that waits for the save: the replies of the save's own IO, a
// retry that the save holds back, or a reply behind a write whose own reply waits for the log.
enum class Saving { OwnIo, Retries, Rewrite, Config };
std::function<void(Engine&)> flush_save(Engine& e, Saving what) {
    const auto a = e.key(lo, "a"), b = e.key(mid, "b"), c = e.key(hi, "c");
    const std::vector<std::string> script = {
        "EVAL_RO", "return{redis.call('GET',KEYS[1]),redis.call('GET',KEYS[2])}", "2", a, b};
    e.connect("W", lo).send({{"MSET", a, "w", b, "w"}, {"MSET", b, "v", a, "v"}});
    e.connect("F", lo).send({{"FLUSHALL"}});
    if (what == Saving::Retries || what == Saving::Config) {
        e.connect("X", hi).send({{"MULTI"}, {"GET", a}, {"GET", b}, {"EXEC"}})
            .send({{"MULTI"}, {"MGET", a, b}, {"SET", c, "x"}, {"EXEC"}});
        e.connect("P", hi).send({{"MSETNX", a, "p", b, "p"}, {"GET", c}, {"MGET", a, b}});
        e.connect("S", hi).send({{"EVAL", kScript, "2", a, b, "s"}, {"GET", c}, script});
    } else {
        e.connect("R", what == Saving::OwnIo ? mid : hi).send({{"SET", c, "r"}, {"GET", c}, {"GET", a}});
        e.conns.back()->logged = what == Saving::Rewrite;
        e.connect("X", mid).send({{"MULTI"}, {"GET", a}, {"GET", b}, {"EXEC"}});
    }
    e.save = Engine::Save::Due;
    e.save_io = mid;
    e.parked = what == Saving::Config;
    return [a, b](Engine& e) {
        e.require(e.conns[1]->last() == "+OK\r\n", "FLUSH answers");
        for (const auto& conn : e.conns)
            for (const auto& reply : conn->replies)
                e.require(reply.compare(0, 5, "*2\r\n$") || same(reply), "no read is torn");
        e.require(same(e.ask({"MGET", a, b})), "a unit survives FLUSH whole or not at all");
    };
}

// Pipelines whose single writes leave a mark in the line of their key (txn_writer_episode).
// C's first command waits at a for U, and U waits at b for the mark of C's last one. That one is free to go.
// a and b lie in different shards of hi.
enum class First { Group, Write };
std::function<void(Engine&)> passed(Engine& e, First first, bool blind = false) {
    const auto a = e.key(hi, "a"), far = e.key(lo, "far");
    auto b = e.key(hi, "b");
    while (e.shard(b) == e.shard(a)) b = e.key(hi, "b");
    auto& c = e.connect("C", mid);
    if (first == First::Group) c.send({{"MSET", a, "c", far, "c"}, {"SET", b, "c"}});
    else c.send({{"SET", a, "old"}, {"SET", a, "c"}, {"SET", b, "c"}});
    e.connect("V", lo).send({{"DEL", a, b, far}});
    auto& u = e.connect("U", hi);
    if (first == First::Group) u.send({{"MULTI"}, {"SET", a, "u"}, {"SET", b, "u"}, {"EXEC"}});
    else u.send({{"DEL", a, b}});
    if (blind) {
        // On a quiet shard V's anchor promotes U to the fast queue. That queue
        // serves markless commands (including C's MSET) before U. To exercise
        // the opposite order, put an unrelated blind record on a's shard.
        // Only that part of U can be looked at in rotation before V's cleanup.
        auto on_a = e.key(hi, "blind");
        while (e.shard(on_a) != e.shard(a)) on_a = e.key(hi, "blind");
        auto& g = e.connect("G", lo).send({{"MSET", on_a, "g", e.key(mid, "away"), "g"}});
        e.parse(g);
        e.pass(hi);
        e.require(!g.done() && e.server.shard(e.shard(a)).store().atomic_may_have_blind_records(),
                  "G has installed on a's shard and still waits on mid");
    }
    return [a, b](Engine& e) {
        e.require(e.conns[0]->last() == "+OK\r\n", "the pipeline is answered");
        for (const auto& key : {a, b}) {
            const auto got = e.ask({"GET", key});
            e.require(got == bulk("c") || got == bulk("u") || got == "$-1\r\n", "a last value: " + got);
        }
    };
}
// C's SET follows C's MSET, which is stored at b and waits at a for E. E waits at b for the SET's mark, if
// it has left one: at D's claim. U is refused by C's MSET, so that D and E take claims.
std::function<void(Engine&)> own_group(Engine& e) {
    const auto a = e.key(lo, "a"), b = e.key(hi, "b"), far = e.key(mid, "far");
    e.connect("C", mid).send({{"MSET", a, "c", b, "c"}, {"SET", b, "own"}});
    e.connect("U", lo).send({{"DEL", a, b}});
    e.connect("D", lo).send({{"MSET", a, "d", b, "d", far, "d"}});
    e.connect("E", hi).send({{"MSET", b, "e", a, "e"}});
    return [a, b](Engine& e) {
        for (const unsigned conn : {0, 2, 3}) e.require(e.conns[conn]->last() == "+OK\r\n", "every write is answered");
        const auto got = e.ask({"MGET", a, b});
        e.require(same(got) || got.ends_with(bulk("own")), "one group's values or C's last write: " + got);
    };
}

std::function<void(Engine&)> msetnx_exec(Engine& e, unsigned c1_lane, unsigned c2_lane) {
    const auto ga = e.key(hi, "ga"), gb = e.key(lo, "gb"), ex = e.key(lo, "ex");
    // A later admission check may independently prevent a stall. Witness
    // the barrier itself at retirement while MULTI is still in the input.
    const auto barriers = e.counter(TxnCounter::GroupBarriers);
    tomo::txn_barrier_witness(true);
    e.connect("C2", c2_lane).send({{"EVAL", kScript, "2", ga, ex, "C2"}});
    e.connect("C1", c1_lane).send({{"MSETNX", ga, "nx", gb, "nx"},
                                   {"MULTI"},
                                   {"SET", ga, "C1"},
                                   {"SET", ex, "C1"},
                                   {"EXEC"}});
    e.connect("C3", lo).send({{"SET", gb, "C3"}});
    return [ga, ex, barriers](Engine& e) {
        tomo::txn_barrier_witness(false);
        e.require(e.counter(TxnCounter::GroupBarriers) == barriers + 1,
                  "MSETNX retires behind its own barrier before MULTI");
        const auto& c1 = *e.conns[1];
        e.require(c1.replies[0] == ":1\r\n" || c1.replies[0] == ":0\r\n", "MSETNX answers");
        e.require(c1.last() == "*2\r\n+OK\r\n+OK\r\n", "C1's EXEC commits");
        const auto a = e.ask({"GET", ga}), x = e.ask({"GET", ex});
        e.require(a == x && (a == bulk("C1") || a == bulk("C2")), "ga and ex come from the same unit");
    };
}

// Rows of tests/claimlive_model.py (W12), keys and lanes as in build_rows().
const std::vector<Row> rows = {
    {"watch-exec", "W12.F1: WATCH, then EXEC, beside another EXEC on the watched key",
     // C2 and C1 arrive on both owners, C2 places ex, C1 validates ex, C2 executes and writes ex.
     {1, 0, 4, 2, 4, 2},
     [](Engine& e) -> std::function<void(Engine&)> {
         const auto ga = e.key(hi, "ga"), ex = e.key(lo, "ex");
         e.watched("C1", mid, ex).send({{"MULTI"}, {"SET", ga, "C1"}, {"EXEC"}});
         e.connect("C2", lo).send({{"MULTI"}, {"SET", ga, "C2"}, {"SET", ex, "C2"}, {"EXEC"}});
         return [ga, ex](Engine& e) {
             const auto& c1 = e.conns[0]->last();
             e.require(c1 == "*1\r\n+OK\r\n" || c1 == "*-1\r\n", "C1 commits or sees its WATCH fail");
             e.require(e.conns[1]->last() == "*2\r\n+OK\r\n+OK\r\n", "C2 commits");
             // C1 writes only if ex is unchanged since its WATCH, so C2 is always the last writer.
             e.require(e.ask({"GET", ga}) == bulk("C2") && e.ask({"GET", ex}) == bulk("C2"),
                       "a watched EXEC never commits over a change of its watched key");
         };
     }},
    {"watch", "W12.F2: WATCH, then EXEC, beside a claim-first script and a plain writer", {},
     [](Engine& e) -> std::function<void(Engine&)> {
         const auto ga = e.key(hi, "ga"), eb = e.key(hi, "eb"), ex = e.key(lo, "ex");
         e.watched("C1", mid, ex).send(
             {{"MULTI"}, {"SET", ga, "C1"}, {"SET", eb, "C1"}, {"EXEC"}});
         e.connect("C2", lo).send({{"EVAL", kScript, "2", ga, ex, "C2"}});
         e.connect("C3", lo).send({{"SET", ex, "C3"}});
         return [ga, eb, ex](Engine& e) {
             const auto& c1 = e.conns[0]->last();
             e.require(c1 == "*2\r\n+OK\r\n+OK\r\n" || c1 == "*-1\r\n",
                       "C1 commits or sees its WATCH fail");
             e.require(e.conns[1]->last() == "+OK\r\n" || e.conns[1]->last() == bulk("OK"),
                       "the script commits: " + e.conns[1]->last());
             e.require(e.conns[2]->last() == "+OK\r\n", "the plain write completes");
             e.require(e.ask({"GET", ga}) == bulk("C2"), "C1 never commits after the script");
             const auto got = e.ask({"GET", ex});
             e.require(got == bulk("C2") || got == bulk("C3"), "ex holds one writer's value");
             e.require(e.ask({"GET", eb}) == (c1[1] == '2' ? bulk("C1") : "$-1\r\n"),
                       "C1's writes land together or not at all");
         };
     }},
    {"msetnx-exec", "W12.F3: MSETNX pipelined before EXEC, beside an older script (W12's lanes)", {},
     [](Engine& e) { return msetnx_exec(e, mid, lo); }},
    {"msetnx-exec-first", "the same with C1 on the lowest lane, so MSETNX can place before the script",
     // The script wounds the placed MSETNX, whose retry lands behind C1's own executing EXEC.
     {0, 1, 3, 5, 5, 3, 5, 6, 5},
     [](Engine& e) { return msetnx_exec(e, lo, mid); }},
    {"pair-msetnx", "E.X04: MSETNX beside blind writes of the same two keys", {},
     [](Engine& e) { return pair(e, units[0]); }},
    {"pair-exec", "E.X04: EXEC beside blind writes of the same two keys", {},
     [](Engine& e) { return pair(e, units[3]); }},
    {"pair-script", "E.X04: a claim-first script beside blind writes of the same two keys", {},
     [](Engine& e) { return pair(e, units[4]); }},
    {"pair-del", "DEL beside blind writes of the same two keys", {},
     [](Engine& e) { return pair(e, units[5]); }},
    {"del-counts", "DELs beside each other, an MSET and an EXEC of the same keys: each counts all or none", {},
     [](Engine& e) -> std::function<void(Engine&)> {
         // hi has two shards of every command here, so it gets one task with two parts.
         const auto a = e.key(hi, "a"), b = e.key(lo, "b");
         auto c = e.key(hi, "c");
         while (e.shard(c) == e.shard(a)) c = e.key(hi, "c");
         e.connect("D1", mid).send({{"DEL", a, b, c}}).send({{"UNLINK", c, b, a, b}});
         e.connect("D2", lo).send({{"DEL", b, c, a}, {"DEL", a, c, b}});
         e.connect("W", hi).send({{"MSET", a, "p", b, "p", c, "p"}, {"MSET", c, "q", b, "q", a, "q"}});
         e.connect("X", mid).send({{"MULTI"}, {"SET", b, "x"}, {"SET", a, "x"}, {"SET", c, "x"}, {"EXEC"}});
         return [a, b, c](Engine& e) {
             for (const unsigned conn : {0, 1})
                 for (const auto& reply : e.conns[conn]->replies)
                     e.require(reply == ":0\r\n" || reply == ":3\r\n", "a DEL counts all or none: " + reply);
             const auto left = e.ask({"EXISTS", a, b, c});
             e.require(left == ":0\r\n" || left == ":3\r\n", "all keys are left or none: " + left);
         };
     }},
    {"passed-group-quiet", "a group release hands the head to an EXEC beside a parked MSET",
     {1, 0, 5, 2, 5, 5},
     [](Engine& e) { return passed(e, First::Group); }},
    {"passed-group", "a unit waits for the mark of a write behind a MSET that waits for the unit",
     // V has a and b, both of C's commands wait, U gets in line. Finish V on lo.
     // Let hi give U the turn at a before mid can finish G.
     {1, 0, 6, 2, 6, 6, 4, 6},
     [](Engine& e) { return passed(e, First::Group, true); }},
    {"passed-write", "the same behind two writes on another key",
     // V has a and b, and C waits. V ends, C's first write goes, and U comes before its second one is looked at.
     {1, 0, 5, 5, 5, 3, 2, 5},
     [](Engine& e) { return passed(e, First::Write); }},
    {"own-group", "a write on a key that a MSET of its own connection has written, beside claimed MSETs",
     // C is stored at b, U is refused there. D has a before C comes to it, then b, and C's SET meets D's claim.
     // E gets in line. D ends just after C has been looked at, and E is next at a.
     {0, 6, 1, 6, 2, 5, 6, 4, 6, 12, 3, 4, 10},
     [](Engine& e) { return own_group(e); }},
    {"flush", "FLUSH closes the door to new units, beside a read that is refused at it",
     // W is undecided on lo when F arrives there, so F raises the barrier. R parses against it.
     {0, 5, 1, 5, 2},
     [](Engine& e) { return flush(e, {"FLUSHALL"}); }},
    {"flush-pipelined", "FLUSH beside reads that wait for their reply behind a unit",
     // F is placed on lo and mid, then P arrives: its unit waits behind F, its GET runs on hi.
     {1, 5, 6, 2, 7},
     [](Engine& e) { return flush_pipelined(e); }},
    {"flush-save", "a save on the IO of a read that a FLUSH waits for", {},
     [](Engine& e) { return flush_save(e, Saving::OwnIo); }},
    {"flush-save-retries", "a save that holds back the retries of units that a FLUSH waits for", {},
     [](Engine& e) { return flush_save(e, Saving::Retries); }},
    {"flush-config", "CONFIG SET appendonly holds back the retries of units that a FLUSH waits for", {},
     [](Engine& e) { return flush_save(e, Saving::Config); }},
    {"flush-rewrite", "the first log rewrite holds the reply before a read that a FLUSH waits for", {},
     [](Engine& e) { return flush_save(e, Saving::Rewrite); }},
};

struct Outcome {
    bool stalled = false;
    uint64_t violations = 0, place_waits = 0, wounds = 0, blind = 0, claimed = 0;
};

std::string text(const Schedule& schedule) {
    std::string out;
    for (const unsigned a : schedule) out += (out.empty() ? "" : ",") + std::to_string(a);
    return out;
}

// `plan` sees the number of actions only once the row's connections exist.
Outcome play(Engine& e, const Row& row, const std::function<Schedule(unsigned)>& plan,
             bool verbose) {
    const auto before = [&](TxnCounter c) { return e.counter(c); };
    const uint64_t ov = before(TxnCounter::OrderViolations), pw = before(TxnCounter::PlaceWaits),
                   wo = before(TxnCounter::Wounds) + before(TxnCounter::GroupWounds),
                   bl = before(TxnCounter::BlindRestarts),
                   cl = before(TxnCounter::GroupClaimedWrites);
    const auto oracle = row.setup(e);
    const Schedule schedule = plan(e.actions());
    Engine::context = std::string(row.name) + " replay " + text(schedule);
    e.log.clear();
    unsigned n = 0;
    for (const unsigned a : schedule) {
        const uint64_t v = e.counter(TxnCounter::OrderViolations);
        e.act(a);
        if (verbose)
            std::printf("  %2u. %s%s\n", ++n, e.action_name(a).c_str(),
                        e.counter(TxnCounter::OrderViolations) != v ? "   [order violation]" : "");
    }
    Outcome out;
    out.stalled = !e.fair();
    out.violations = e.counter(TxnCounter::OrderViolations) - ov;
    out.place_waits = e.counter(TxnCounter::PlaceWaits) - pw;
    out.wounds = e.counter(TxnCounter::Wounds) + e.counter(TxnCounter::GroupWounds) - wo;
    out.blind = e.counter(TxnCounter::BlindRestarts) - bl;
    out.claimed = e.counter(TxnCounter::GroupClaimedWrites) - cl;
    if (!out.stalled) {
        oracle(e);
        e.close_all();
    }
    return out;
}

Schedule schedule_of(uint64_t seed, unsigned actions, unsigned length) {
    Schedule out(length);
    for (auto& a : out) {
        seed += 0x9e3779b97f4a7c15ull;
        uint64_t z = seed;
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        a = (z ^ (z >> 31)) % actions;
    }
    return out;
}

[[noreturn]] void fail() {
    std::fflush(stdout);
    std::_Exit(1);  // the stalled units still hold claims
}

// Per-thread engine state belongs to one Server, so every row runs in its own process.
void isolated(const std::function<void()>& row) {
    std::fflush(stdout);
    const pid_t child = fork();
    if (!child) {
        row();
        std::fflush(stdout);
        std::_Exit(0);
    }
    int status = 1;
    Engine::require(child > 0 && waitpid(child, &status, 0) == child, "row process");
    if (WIFSIGNALED(status)) std::printf("FAIL %s: signal %d\n", Engine::context.c_str(), WTERMSIG(status));
    if (status) fail();
}

// The row's directed schedule, then seeded ones.
void explore(const Row& row, unsigned seeds) {
    auto& e = *new Engine;  // never torn down: the process ends with the row
    Outcome sum;
    for (unsigned n = 0; n <= seeds; ++n) {
        // Half of the schedules are short, so that fair rounds meet every early state too.
        const auto out = play(
            e, row,
            [&](unsigned actions) {
                return n ? schedule_of(n - 1, actions, n % 2 ? (n - 1) % 24 : 48) : row.directed;
            },
            false);
        if (out.stalled || out.violations) {
            if (out.stalled) e.print_stall();
            std::printf("FAIL %s schedule=%u stalled=%d order_violations=%llu\n  %s\n", row.name, n,
                        out.stalled, (unsigned long long)out.violations, Engine::context.c_str());
            fail();
        }
        sum.place_waits += out.place_waits;
        sum.wounds += out.wounds;
        sum.blind += out.blind;
        sum.claimed += out.claimed;
    }
    std::printf("PASS %s schedules=%u placement_waits=%llu wounds=%llu blind_restarts=%llu "
                "claimed_writes=%llu order_violations=0 stalls=0\n",
                row.name, seeds + 1, (unsigned long long)sum.place_waits,
                (unsigned long long)sum.wounds, (unsigned long long)sum.blind,
                (unsigned long long)sum.claimed);
    const bool pair = !std::strncmp(row.name, "pair-", 5);
    Engine::require(!seeds || e.save_waits || (sum.place_waits && sum.wounds && (!pair || sum.claimed)),
                    "the schedules reach the conflicts of the row");
}

// E.X04: one unit on a hot key beside a blind flow that never leaves the key free. F1 and F2 write
// it with second keys on different owners, in an order that has one of their groups undecided there
// at every pass of the hot key's owner, which is where the unit is polled. F3 shares no key with
// them. Every parser, owner and retry lane runs in every cycle and every backoff elapses, so the
// schedule is fair: a unit that never answers is starved by the rules.
void pressure(const Unit& unit, unsigned cycles) {
    auto& e = *new Engine;
    const auto hot = e.key(hi, "hot"), other = e.key(lo, "other");
    const auto f1 = e.key(lo, "f1"), f2 = e.key(mid, "f2"), d1 = e.key(hi, "d"), d2 = e.key(lo, "d");
    e.connect("F1", lo), e.connect("F2", mid), e.connect("F3", hi), e.connect("U", mid);
    const unsigned n = e.conns.size();
    unsigned answered[3] = {};
    const auto pass = [&](unsigned owner) { e.act(n + owner); };
    const auto flow = [&](unsigned i, const std::vector<std::string>& command) {
        auto& conn = *e.conns[i];
        if (conn.done()) {
            answered[i] += conn.chunks.size();
            conn.chunks.clear(), conn.replies.clear(), conn.sent = 0;
            conn.send({command});
        }
        e.act(i);
    };
    auto& u = *e.conns[3];
    const auto cycle = [&](unsigned c) {
        // Caching a cold EVAL advances F1's dispatch generation. The parser
        // leaves the whole frame in place and no ROB entry can wake it.
        // Poll this parser too, without giving the unit an extra owner pass.
        if (u.c.has_input()) e.act(3);
        const auto v = std::to_string(c);
        flow(0, {"MSET", hot, v, f1, v}), pass(hi), pass(mid);
        flow(1, {"MSET", hot, v, f2, v});  // MSET is the only blind group
        pass(hi), pass(lo);
        flow(2, {"MSET", d1, v, d2, v});
        for (unsigned io = 0; io < Engine::kOwners; ++io) e.act(n + Engine::kOwners + io);
        virtual_ns += 1000000;
        e.log.clear();
    };
    Engine::context = std::string("pressure ") + unit.name;
    unsigned c = 0;
    while (c < 4) cycle(c++);
    u.send(unit.commands(hot, other));
    e.act(3);
    const unsigned started = c;
    unsigned before[3] = {answered[0], answered[1], answered[2]};
    while (!u.done() && c - started < cycles) {
        cycle(c++);
        // The first EVAL can publish a script cache generation, revoking
        // F1's pass before it consumes the frame. A fair cycle visits this
        // buffered connection too. Never send a second request.
        if (u.c.has_input()) e.act(3);
    }
    e.require(u.sent == 1 && u.c.rpos() == u.c.rlen() &&
              u.c.rob().dispatch_id() == u.chunks.front().second,
              "pressure unit published each input frame exactly once");
    const bool done = u.done();
    std::printf("%s pressure %s: %s %u cycles, blind_restarts=%llu order_violations=%llu; meanwhile "
                "F1 %u, F2 %u and the disjoint F3 %u commands\n",
                done ? "PASS" : "FAIL", unit.name, done ? "answered after" : "no answer in",
                c - started, (unsigned long long)e.counter(TxnCounter::BlindRestarts),
                (unsigned long long)e.counter(TxnCounter::OrderViolations), answered[0] - before[0],
                answered[1] - before[1], answered[2] - before[2]);
    if (!done) fail();
    e.require(!e.counter(TxnCounter::OrderViolations), "no order violation");
    e.require(answered[2] - before[2] + 1 >= c - started, "the disjoint flow ran in every cycle");
    // Without a refused unit every write is blind again and every flow answers in every cycle.
    for (const unsigned end = c + 4; c < end;) cycle(c++);
    const auto claimed = e.counter(TxnCounter::GroupClaimedWrites);
    e.require(claimed, "some of the flow's writes took claims behind the unit");
    for (unsigned i = 0; i < 3; ++i) before[i] = answered[i];
    for (const unsigned end = c + 16; c < end;) cycle(c++);
    std::string after = "after the unit: " +
                        std::to_string(e.counter(TxnCounter::GroupClaimedWrites) - claimed) +
                        " claimed writes, answers in 16 cycles";
    bool all = e.counter(TxnCounter::GroupClaimedWrites) == claimed;
    for (unsigned i = 0; i < 3; ++i) {
        after += " " + std::to_string(answered[i] - before[i]);
        all &= answered[i] - before[i] == 16;
    }
    e.require(all, after);
    e.require(e.fair(), "the flows end");
    e.close_all();
}

// User instructions of one multi-key write, from parse to retirement, on a server that never sees
// a claim unit. The fixture's v13-claims-cost runs it over this tree and over an older src/.
void cost(unsigned commands) {
    perf_event_attr attr{};
    attr.type = PERF_TYPE_HARDWARE;
    attr.size = sizeof(attr);
    attr.config = PERF_COUNT_HW_INSTRUCTIONS;
    attr.disabled = attr.exclude_kernel = attr.exclude_hv = 1;
    const int fd = syscall(SYS_perf_event_open, &attr, 0, -1, -1, 0);
    Engine::require(fd >= 0, "instructions:u is countable");
    for (const char* verb : {"MSET", "UNLINK"})
        for (const unsigned keys : {2u, 8u}) {
            auto& e = *new Engine;
            auto& c = e.connect("C", mid);
            std::vector<std::string> command{verb};
            for (unsigned k = 0; k < keys; ++k) {
                command.push_back(e.key(k % Engine::kOwners, "cost"));
                if (!std::strcmp(verb, "MSET")) command.push_back("value");
            }
            // Counts the parse (dispatch) or the three owner passes with the retirement they allow.
            const auto run = [&](unsigned n, bool parse) {
                uint64_t total = 0;
                ioctl(fd, PERF_EVENT_IOC_RESET, 0);
                while (n--) {
                    c.chunks.clear(), c.replies.clear(), c.sent = 0, e.log.clear();
                    c.send({command});
                    if (parse) ioctl(fd, PERF_EVENT_IOC_ENABLE, 0);
                    e.act(0);
                    ioctl(fd, parse ? PERF_EVENT_IOC_DISABLE : PERF_EVENT_IOC_ENABLE, 0);
                    for (unsigned a = 1; a <= Engine::kOwners; ++a) e.act(a);
                    if (!parse) ioctl(fd, PERF_EVENT_IOC_DISABLE, 0);
                    e.require(c.done(), "one round completes the write");
                }
                Engine::require(read(fd, &total, sizeof(total)) == sizeof(total), "counter read");
                return double(total);
            };
            run(commands / 10, true);
            const double parse = run(commands, true) / commands, rest = run(commands, false) / commands;
            std::printf("%-6s %u keys: %8.1f instructions to dispatch, %8.1f to execute and retire\n",
                        verb, keys, parse, rest);
        }
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    tomo::g_ring_epoll_mode = true;  // eventfd mailboxes only
    if (argc >= 2 && !std::strcmp(argv[1], "rl")) {
        Engine::local_reorder = true;
        --argc, ++argv;
        std::printf("read-local 1, reorder 1\n");
    }
    Engine::require(argc >= 2 && tomo::command_registry_init(false),
                    "usage: [rl] list | all [seeds] | <row> [seeds] | <row> replay <a,b,c,...>");
    const std::string want = argv[1];
    if (want == "cost") {
        cost(argc > 2 ? std::atoi(argv[2]) : 20000);
        std::fflush(stdout);
        std::_Exit(0);
    }
    if (want == "list") {
        std::puts("drain-boundary     parked blind writes inside a singleton EXEC");
        for (const auto& row : rows) std::printf("%-18s %s\n", row.name, row.what);
        for (const auto& unit : units) std::printf("pressure-%-9s E.X04: %s under a blind flow\n",
                                                   unit.name, unit.name);
        return 0;
    }
    const bool replay = argc == 4 && !std::strcmp(argv[2], "replay");
    const unsigned count = argc > 2 && !replay ? std::atoi(argv[2]) : 0;
    bool known = false;
    if (want == "all" || want == "drain-boundary") {
        known = true;
        isolated([] { (new Engine)->drain_boundary(); });
    }
    for (const auto& row : rows) {
        if (want != "all" && want != row.name) continue;
        known = true;
        if (!replay) {
            isolated([&] { explore(row, argc > 2 ? count : 20000); });
            continue;
        }
        Schedule schedule;
        for (char* p = std::strtok(argv[3], ","); p; p = std::strtok(nullptr, ","))
            schedule.push_back(std::atoi(p));
        auto& e = *new Engine;
        const auto out = play(e, row, [&](unsigned) { return schedule; }, true);
        for (const auto& reply : e.log) std::printf("  %s\n", reply.c_str());
        if (out.stalled) e.print_stall();
        std::printf("%s %s stalled=%d order_violations=%llu\n",
                    out.stalled || out.violations ? "FAIL" : "PASS", row.name, out.stalled,
                    (unsigned long long)out.violations);
        if (out.stalled || out.violations) fail();
    }
    for (const auto& unit : units) {
        if (want != "all" && want != "pressure" && want != std::string("pressure-") + unit.name)
            continue;
        known = true;
        isolated([&] { pressure(unit, want != "all" && count ? count : 2000); });
    }
    Engine::require(known, "known row (see list)");
    std::fflush(stdout);
    std::_Exit(0);
}
