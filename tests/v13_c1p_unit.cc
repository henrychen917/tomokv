// C1p: a shard handoff through production owners, IO loops, rings and connections.
//
// Four workers, each on a thread of its own because production binds owner state to the thread. A
// baton lets one of them run one pass at a time, in run_loop's order, so every schedule below is
// exact and nothing here sleeps for luck. A (0) gives shard S to B (1). C (2) and P (3) are peers.
// S belongs to A, X to C, Y to B.
#include "src/core/io_loop.h"

#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <string>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>

namespace tomo {
struct Setup {
    bool read_local = false, reorder = false;
    bool log = false, always = false;  // an append only file, and appendfsync always
    int loans = 0;                     // zc-min. Without loans no return channel exists.
};
struct CoreConcurrencyTest {
    using Stage = shard_seal::Stage;
    static constexpr uint32_t A = 0, B = 1, C = 2, P = 3, N = 4;
    inline static unsigned failures = 0;

    static void require(bool ok, const char* what) {  // the schedule could not be set up
        if (ok) return;
        std::printf("  UNARMED %s\n", what);
        std::fflush(stdout);
        std::_Exit(2);
    }
    static void check(bool ok, const std::string& what) {
        if (!ok) std::printf("  FAIL %s\n", what.c_str());
        failures += !ok;
    }
    static std::string wire(std::initializer_list<std::string> words) {
        std::string out = "*" + std::to_string(words.size()) + "\r\n";
        for (const auto& word : words)
            out += "$" + std::to_string(word.size()) + "\r\n" + word + "\r\n";
        return out;
    }
    static std::string bulk(const std::string& value) {
        return "$" + std::to_string(value.size()) + "\r\n" + value + "\r\n";
    }

    struct Peer {
        int fd = -1;
        Client* client = nullptr;
        uint64_t id = 0;
        uint32_t home = 0;
    };

    // Every case has a process of its own, which ends the workers. Nothing here is torn down.
    struct Crew {
        Server server;
        std::unique_ptr<ExLoop[]> owners{new ExLoop[N]};
        std::unique_ptr<IoLoop[]> ios{new IoLoop[N]};
        std::mutex baton;
        std::condition_variable turn;
        std::function<void()> job;
        uint32_t runner = UINT32_MAX;
        std::vector<std::thread> threads;
        uint64_t next_id = 100;

        std::string log_dir;      // empty: no append only file
        bool writer_runs = true;  // P is the log writer; it can serve and answer without writing

        explicit Crew(const Setup& setup = {}) {
            cpu_set_t allowed;
            CPU_ZERO(&allowed);
            require(!sched_getaffinity(0, sizeof(allowed), &allowed), "affinity");
            std::string domain, workers;
            unsigned n = 0;
            for (int cpu = 0; cpu < CPU_SETSIZE && n < N; ++cpu) {
                if (!CPU_ISSET(cpu, &allowed)) continue;
                if (n++) {
                    domain += '+';
                    workers += ',';
                }
                domain += std::to_string(cpu);
                workers += "ifid@" + std::to_string(cpu);
            }
            require(n == N && server.topo_.declare(domain.c_str()) &&
                        server.placement_.build_fused(server.topo_, workers.c_str()),
                    "four workers");
            Config config;
            config.thread_mode = ThreadMode::Fused;
            config.shards = 8;
            config.databases = 1;
            config.read_local = setup.read_local;
            config.reorder = setup.reorder;
            config.zc_min = setup.loans;
            config.key_lb = config.client_lb = 0;
            config.save.clear();
            if (setup.log) {
                char name[] = "/tmp/v13-c1p-XXXXXX";
                require(::mkdtemp(name), "a directory for the log");
                log_dir = name;
                config.dir = log_dir.c_str();
                config.appendonly = true;
                config.appendfsync =
                    setup.always ? AppendFsyncPolicy::Always : AppendFsyncPolicy::Everysec;
            }
            require(server.init(config), "server");
            command_bind_server(&server);
            std::string error;
            require(acl_initialize(server, server.cfg(), error), "ACL");
            for (uint32_t tid = 0; tid < N; ++tid)
                threads.emplace_back([this, tid] { serve(tid); });
            // The last worker first: it is the log writer, and the others wait for its file.
            for (uint32_t tid = N; tid--;) on(tid, [this, tid] { boot(tid); });
        }

        void serve(uint32_t tid) {
            for (;;) {
                std::unique_lock lock(baton);
                turn.wait(lock, [&] { return runner == tid; });
                job();
                runner = UINT32_MAX;
                turn.notify_all();
            }
        }
        // Run this on that worker's own thread and wait for it.
        void on(uint32_t tid, std::function<void()> work) {
            std::unique_lock lock(baton);
            job = std::move(work);
            runner = tid;
            turn.notify_all();
            turn.wait(lock, [&] { return runner == UINT32_MAX; });
        }

        void boot(uint32_t tid) {  // as genthread.cc, without listeners and recovery
            ThreadCtx& self = server.thread(tid);
            multi_bind_retry_lane(server, tid);
            require(self.init_task_inbox_local_fused(task_lane_slots(N, server.nshards())) &&
                        owners[tid].init(&server, &self) && ios[tid].init(&server, &self, "", 0),
                    "worker");
            self.bind_io_context(&ios[tid]);
            owners[tid].activate_fused();
            ios[tid].bind_fused_executor(&owners[tid]);
            owners[tid].bind_fused_completion(&ios[tid], [](void* io, Client* client) {
                static_cast<IoLoop*>(io)->fused_executor_completion(client);
            });
            if (server.read_local_enabled()) {
                owners[tid].bind_read_local_demotion(
                    &ios[tid], [](void* io, Client* client, const uint64_t* probed,
                                  const ReadLocalFallbackReason* fallbacks, uint32_t count,
                                  uint32_t& demoted) {
                        return static_cast<IoLoop*>(io)->fused_demote_local_read_batch(
                            client, probed, fallbacks, count, demoted);
                    });
                self.publish_read_local_quiescent(server.read_local_epoch());
                self.set_read_local_lane_active(true);
                ios[tid].read_local_bookkeeping_ = true;
            }
            // For the life of this thread, as run_loop binds them for its own.
            new wblat::Binding(server.wb_group_thread(tid));
            ios[tid].wb_group_bind();
            self.set_ring(&ios[tid].ring_);
            self.set_wb_engine(&ios[tid].wb_);
            if (server.aof().configured()) {
                std::string error;
                require(server.aof().bind_writer(self, ios[tid].ring_, error), "the log");
                ios[tid].aof_bound_ = true;
            }
            self.publish_ready_role(Role::Ifid);
        }

        // One pass in run_loop's order.
        void pass_here(uint32_t tid, bool control = true) {
            IoLoop& io = ios[tid];
            PassRequestWindow requests;
            const uint64_t pass_ns = now_ns();
            auto* const groups = server.wb_group_thread(tid);
            groups->pass(pass_ns);
            Server::DatabaseWorkScope work(server, tid);
            io.lb_pass_begin();
            io.boundary_pass_begin();
            io.refresh_notify_config();
            if (server.climon_armed() != io.climon_armed_cached_) io.climon_refresh_armed();
            io.client_cron_started_ = true;
            io.fused_executor_->long_yield_begin_rotation();
            io.reap_dead();
            io.scatter_pool_.reap_deferred();
            (void)server.idle_deadlines(tid).service(pass_ns);
            io.cached_now_ms_ = pass_ns / 1000000;
            io.cached_now_s_ = static_cast<uint32_t>(io.cached_now_ms_ / 1000);
            io.ring_.submit_and_reap();
            io.ring_.for_each_cqe(
                [&](io_uring_cqe* cqe) { io.on_cqe<false, false, true>(cqe); });
            io.msr_publish();
            if (io.self_->take_task_room() && !groups->room.empty()) groups->room.invalidate(now_ns());
            if (!io.capacity_waiters_.empty())
                (void)io.capacity_wait_retry(
                    [&](Client* c) { return io.parse_entry<false, kGenthreadIfidBatchOps>(c); });
            (void)io.scatter_pool_.refresh_snapshot_floor(server, tid);
            (void)multi_owner_pass_entry(io);
            if (io.aof_writer_bound() && writer_runs)
                (void)server.aof().writer_pass(*io.self_, io.ring_);
            if (!io.deferred_timers_.empty()) (void)io.deferred_timer_pass(io.cached_now_ms_);
            (void)io.flush_borrow_releases();
            (void)io.flush_ready<false, false, true, false, false>();
            (void)io.boundary_control_pass<false>();
            if (control) (void)io.handoff_pass();
            if (io.client_cron_started_ && io.cached_now_ms_ >= io.client_cron_beat_ms_) {
                const uint32_t hz = server.client_hz();
                (void)io.client_cron_pass(hz);
                io.client_cron_beat_ms_ = io.cached_now_ms_ + 1000 / hz;
            }
            if (io.save_cron_writer_ && io.cached_now_ms_ >= io.save_cron_beat_ms_) {
                (void)server.save_cron_pass(*io.self_, io.ring_);
                io.save_cron_beat_ms_ = io.cached_now_ms_ + 1000;
            }
            io.ring_.submit_and_reap();
        }
        void pass(uint32_t tid, unsigned n = 1) {
            on(tid, [=, this] {
                for (unsigned i = 0; i < n; ++i) pass_here(tid);
            });
        }
        void round(std::initializer_list<uint32_t> tids, unsigned n = 1) {
            while (n--)
                for (uint32_t tid : tids) pass(tid);
        }
        void all(unsigned n = 1) { round({A, B, C, P}, n); }
        // For what comes by the clock: an owner's ten-millisecond beat, or the disk.
        template <class Done>
        bool soon(Done done) {
            for (int i = 0; i < 10000 && !done(); ++i) {
                ::usleep(500);
                all();
            }
            return done();
        }

        // ---- the handoff ----
        int32_t shard_of(uint32_t owner) const {
            for (int32_t sid = 0; sid < server.nshards(); ++sid)
                if (server.worker_of_shard(sid) == owner) return sid;
            std::abort();
        }
        Stage stage() const { return server.handoff_word().stage(); }
        const shard_seal::Stats& stats() const { return server.handoff_board().stats; }
        static uint64_t read(const std::atomic<uint64_t>& cell) { return cell.load(); }
        uint64_t moved() const { return read(stats().moved); }
        uint64_t lifted(shard_seal::Lift why) const { return read(stats().lifted[size_t(why)]); }

        void install(int32_t sid, uint32_t to) {
            std::string error;
            // Slow hands: the round is priced at a minute, so no deadline interferes.
            server.handoff_board().expired(30'000'000'000);
            if (!server.handoff_install(uint64_t(sid), to, error)) {
                std::printf("  UNARMED install: %s\n", error.c_str());
                std::fflush(stdout);
                std::_Exit(2);
            }
        }
        // Up to the moment when the owner has published the seal, and nobody else has seen it.
        void seal(int32_t sid, uint32_t to = B) {
            const uint32_t from = server.worker_of_shard(sid);
            install(sid, to);
            for (uint32_t tid = 0; tid < N; ++tid)
                if (tid != from) pass(tid);
            pass(from);
            require(stage() == Stage::Seal, "the seal is open");
        }
        bool settle(unsigned passes = 200) {
            while (passes-- && server.handoff_word().live()) all();
            return !server.handoff_word().live();
        }
        // The lists, the route and the router agree, and every shard is in exactly one list.
        void check_custody(const char* when) {
            std::vector<unsigned> seen(server.nshards());
            for (uint32_t tid = 0; tid < N; ++tid)
                for (Shard* shard : server.thread(tid).shards()) {
                    ++seen[shard->id()];
                    check(server.worker_of_shard(shard->id()) == tid &&
                              server.router_.owner_of_bucket(shard->bucket_begin()) == tid &&
                              server.router_.owner_of_bucket(shard->bucket_end() - 1) == tid,
                          std::string(when) + ": list and route disagree");
                }
            for (unsigned n : seen) check(n == 1, std::string(when) + ": a shard is not in one list");
            check(server.router_.transfer_phase() == Router::TransferPhase::Idle,
                  std::string(when) + ": the router still holds a transfer");
            check(server.lb_stage() == LbStage::Idle, std::string(when) + ": a transition is open");
        }

        // ---- connections ----
        Peer connect(uint32_t home) {
            int fds[2];
            require(!::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), "socket pair");
            Peer peer{fds[1], new Client(fds[0]), ++next_id, home};
            peer.client->set_authenticated(true);
            peer.client->set_acl_user_idx(kAclDefaultUser);
            peer.client->set_id(peer.id);
            on(home, [&] {
                server.client_accepted();
                ios[home].adopt_client<false, true>(peer.client, true);
            });
            return peer;
        }
        static void send(const Peer& peer, const std::string& bytes) {
            require(::send(peer.fd, bytes.data(), bytes.size(), MSG_DONTWAIT) ==
                        static_cast<ssize_t>(bytes.size()), "peer input");
        }
        static std::string receive(const Peer& peer) {
            std::string out;
            char block[65536];
            ssize_t n;
            while ((n = ::recv(peer.fd, block, sizeof(block), MSG_DONTWAIT)) > 0) out.append(block, n);
            return out;
        }
        std::string ask(const Peer& peer, const std::string& request, unsigned passes = 60) {
            send(peer, request);
            std::string out;
            while (passes-- && out.empty()) {
                all();
                out = receive(peer);
            }
            return out;
        }
        std::string key(int32_t sid, const std::string& tag) {
            for (unsigned i = 0;; ++i) {
                const std::string name = tag + std::to_string(i);
                if (server.router().shard_of(FlatStore::hash_key(
                        Slice(name.data(), uint32_t(name.size())))) == sid)
                    return name;
            }
        }
        bool gone(const Peer& peer) const {
            for (const Client* client : ios[peer.home].self_->clients())
                if (client->id() == peer.id) return false;
            for (const Client* client : ios[peer.home].active_.v)
                if (client->id() == peer.id) return false;
            return true;
        }

        // ---- sleeping and ringing ----
        // The worker's own last step before it sleeps. False: it has found something to do.
        bool lie_down(uint32_t tid) {
            bool quiet = false;
            for (unsigned i = 0; i < 8 && !quiet; ++i) {
                on(tid, [&] {
                    IoLoop& io = ios[tid];
                    while (io.ring_.buffered_completion_ready())
                        io.ring_.for_each_cqe(
                            [&](io_uring_cqe* cqe) { io.on_cqe<false, false, true>(cqe); });
                    io.self_->arm_blocked();
                    quiet = !io.idle_work_pending(nullptr);
                    if (!quiet) io.self_->clear_blocked();
                });
                if (!quiet) pass(tid);
            }
            if (!quiet) on(tid, [&] {
                IoLoop& io = ios[tid];
                std::printf("  awake %u: boundary %d config %d climon %d cron %d receive %d inbound %d "
                            "bell %d ring %d handoff %d snapshot-writer %d retry %d\n", tid,
                            server.boundary_stage() != io.boundary_stage_snapshot_,
                            server.dispatch_version() != io.notify_config_version_,
                            server.climon_armed() != io.climon_armed_cached_,
                            !io.client_cron_started_,
                            io.receive_work_pending_, io.self_->any_fused_inbound(),
                            io.fused_executor_->fused_owner_ready(),
                            io.fused_executor_->ring().buffered_completion_ready(), io.handoff_due(),
                            io.self_->snapshot_writer_bound(),
                            server.multi_retry_lane(tid).head.load() != nullptr);
            });
            return quiet;
        }
        // Has anybody rung since? There is no timer here that could answer instead.
        bool rung(uint32_t tid) {
            bool bell = false;
            on(tid, [&] {
                IoLoop& io = ios[tid];
                io.ring_.submit_and_reap();
                bell = io.ring_.buffered_completion_ready();
                io.self_->clear_blocked();
            });
            return bell;
        }
    };

    // ---- cases ----------------------------------------------------------------------------------

    // Both directions, with data, an expiring key and a changed limit.
    static void moves_everything() {
        Crew& crew = *new Crew;
        const int32_t S = crew.shard_of(A), X = crew.shard_of(C);
        const auto p = crew.connect(P), b = crew.connect(B);
        for (int i = 0; i < 40; ++i) {
            const auto k = crew.key(i % 2 ? S : X, "k" + std::to_string(i) + ".");
            check(crew.ask(p, wire({"SET", k, "v" + std::to_string(i)})) == "+OK\r\n", "set");
        }
        const auto brief = crew.key(S, "brief.");
        check(crew.ask(p, wire({"SET", brief, "x", "PX", "30"})) == "+OK\r\n", "set with a TTL");
        for (uint32_t to : {B, C, A, B, A}) {
            const uint64_t before = crew.moved();
            crew.install(S, to);
            check(crew.settle() && crew.moved() == before + 1, "a handoff did not end");
            check(crew.server.worker_of_shard(S) == to, "the shard went elsewhere");
            crew.check_custody("after a move");
            for (int i = 0; i < 40; ++i) {
                const auto k = crew.key(i % 2 ? S : X, "k" + std::to_string(i) + ".");
                check(crew.ask(i % 3 ? p : b, wire({"GET", k})) == bulk("v" + std::to_string(i)),
                      "a value changed");
            }
        }
        ::usleep(40000);
        const uint32_t owner = crew.server.worker_of_shard(S);
        crew.all(20);
        check(crew.server.shard(S).store().size() == 20,
              "worker " + std::to_string(owner) + " does not expire keys of a shard it was given");
    }

    // Unrelated clients go on, S's frames wait unread, and the new owner runs them in order.
    static void frames_wait() {
        Crew& crew = *new Crew;
        const int32_t S = crew.shard_of(A), X = crew.shard_of(C);
        const auto s1 = crew.connect(P), x1 = crew.connect(P), late = crew.connect(C);
        const auto sk = crew.key(S, "s"), xk = crew.key(X, "x");
        crew.seal(S);
        crew.pass(P);
        crew.pass(B);  // C has not answered: the seal stays open
        const uint64_t runs = crew.server.lb_epoch();
        Crew::send(s1, wire({"SET", sk, "1"}) + wire({"APPEND", sk, "2"}) + wire({"GET", sk}));
        Crew::send(x1, wire({"SET", xk, "a"}) + wire({"GET", xk}) + wire({"PING"}));
        for (int i = 0; i < 6; ++i) {
            crew.round({P, A, B});
            crew.on(C, [&] { crew.pass_here(C, false); });  // C serves, but does not reach its tail
        }
        check(crew.stage() == Stage::Seal, "claimed without C's answer");
        check(Crew::receive(x1) == "+OK\r\n" + bulk("a") + "+PONG\r\n", "an unrelated client waited");
        check(Crew::receive(s1).empty(), "a frame on the sealed shard was answered");
        check(Crew::read(crew.stats().frames_held) > 0, "no frame was held");
        // Whatever cannot name its shards waits as well, and local commands do not.
        Crew::send(x1, wire({"DBSIZE", "NOW"}) + wire({"PING"}));
        crew.round({P, A, B}, 4);
        check(Crew::receive(x1).empty(), "a command on all shards overtook the seal");
        check(crew.server.worker_of_shard(S) == A && crew.server.lb_epoch() == runs, "moved early");
        // C reads a frame for S in the pass in which it meets the seal. That one still counts.
        Crew::send(late, wire({"SET", crew.key(S, "late"), "7"}));
        check(crew.settle() && crew.server.worker_of_shard(S) == B, "the handoff did not end");
        crew.all(6);
        check(Crew::receive(s1) == "+OK\r\n:2\r\n" + bulk("12"), "held frames lost their order");
        check(Crew::receive(late) == "+OK\r\n", "the last frame before the latch was lost");
        check(Crew::receive(x1) == ":3\r\n+PONG\r\n", "the held broad command was lost");
        crew.check_custody("after held frames");
    }

    // An operation that is still running on another owner keeps its IO from answering.
    static void unfinished_work_counts() {
        Crew& crew = *new Crew;
        const int32_t S = crew.shard_of(A), X = crew.shard_of(C);
        const auto p = crew.connect(P);
        const auto sk = crew.key(S, "s"), xk = crew.key(X, "x");
        crew.install(S, B);
        crew.round({B, C, P});
        Crew::send(p, wire({"MSET", sk, "1", xk, "2"}));
        crew.pass(A);  // publishes the seal
        require(crew.stage() == Stage::Seal, "the seal is open");
        crew.pass(P);  // reads the MSET, posts it, latches
        crew.pass(B);
        for (int i = 0; i < 5; ++i) crew.round({A, B, P});
        check(crew.stage() == Stage::Seal && crew.server.worker_of_shard(S) == A,
              "claimed while half of an MSET had not run");
        check(!crew.ios[P].handoff_desk().answered, "P answered with an unfinished MSET");
        check(crew.settle() && crew.server.worker_of_shard(S) == B, "the handoff did not end");
        crew.all(3);
        check(Crew::receive(p) == "+OK\r\n", "the MSET was lost");
        check(crew.ask(p, wire({"MGET", sk, xk})) == "*2\r\n" + bulk("1") + bulk("2"), "torn");
    }

    // L.W06 on the new path. The wake of a parked command does not become an operation behind the
    // answer of its IO, and afterwards room, post and ring go to the same owner.
    static void parked_commands_resume_later() {
        for (const bool stream : {false, true}) {
            Crew& crew = *new Crew;
            const int32_t S = crew.shard_of(A), X = crew.shard_of(C);
            const auto waiter = crew.connect(P), other = crew.connect(C);
            const auto sk = crew.key(S, "s"), xk = crew.key(X, "x");
            const char* name = stream ? "XREAD" : "BLMOVE";
            Crew::send(waiter, stream ? wire({"XREAD", "BLOCK", "0", "STREAMS", xk, sk, "0", "0"})
                                      : wire({"BLMOVE", xk, sk, "LEFT", "RIGHT", "0"}));
            crew.all(6);
            require(crew.server.blocking_waiters() == (stream ? 2u : 1u), "the command is parked");
            crew.seal(S);
            crew.pass(P);
            check(crew.ios[P].handoff_desk().answered,
                  std::string(name) + ": a parked command held the answer back");
            // C is still free to start work on its own shard: this makes the parked command ready.
            Crew::send(other, stream ? wire({"XADD", xk, "1-1", "f", "v"}) : wire({"RPUSH", xk, "e"}));
            for (int i = 0; i < 4; ++i) {
                crew.on(C, [&] { crew.pass_here(C, false); });
                crew.round({P, A, B});
            }
            check(Crew::read(crew.stats().starts_held) > 0, std::string(name) + ": it was not held");
            check(crew.stage() == Stage::Seal, std::string(name) + ": claimed early");
            check(Crew::receive(waiter).empty(), std::string(name) + ": resumed behind the answer");
            check(crew.settle() && crew.server.worker_of_shard(S) == B, "the handoff did not end");
            // No timer runs here, so a post without its ring would leave this unanswered.
            crew.all(8);
            const auto got = Crew::receive(waiter);
            check(stream ? got.find("1-1") != std::string::npos : got == bulk("e"),
                  std::string(name) + ": not resumed: " + got);
            check(!Crew::receive(other).empty(), "the push itself was not answered");
            if (!stream)
                check(crew.ask(other, wire({"LRANGE", sk, "0", "-1"})) == "*1\r\n" + bulk("e"),
                      "the element did not arrive");
            check(crew.soon([&] { return crew.server.blocking_waiters() == 0; }), "a waiter is left over");
        }
    }

    // A client dies behind the answer. Its WATCH stays owed and goes to whoever owns the shard.
    static void watch_is_removed_by_the_owner() {
        for (const bool lift : {false, true}) {
            Crew& crew = *new Crew;
            const int32_t S = crew.shard_of(A);
            const auto p = crew.connect(P);
            check(crew.ask(p, wire({"WATCH", crew.key(S, "w")})) == "+OK\r\n", "watch");
            require(crew.server.shard(S).has_watches(), "the WATCH is on the shard");
            crew.seal(S);
            crew.pass(P);
            crew.pass(B);
            ::close(p.fd);
            crew.round({P, A, B}, 5);
            check(Crew::read(crew.stats().debts_held) > 0, "the WATCH was not held back");
            check(crew.server.shard(S).has_watches(), "somebody ran it on the sealed shard");
            for (uint32_t tid = 0; tid < N; ++tid)
                check(!crew.server.thread(tid).any_ex_inbound(), "it was posted");
            const uint32_t owner = lift ? A : B;
            if (lift) {
                std::lock_guard lock(crew.server.shape_transition_mutex());
                check(crew.server.handoff_withdraw(), "the seal did not give way");
            } else {
                check(crew.settle(), "the handoff did not end");
            }
            check(crew.server.worker_of_shard(S) == owner, "wrong owner");
            crew.all(12);
            check(!crew.server.shard(S).has_watches(), "the WATCH outlived its client");
            check(crew.gone(p), "the client was not freed");
            crew.check_custody("after a WATCH debt");
        }
    }

    // The same for a borrowed value: the reply leaves behind the answer, the pin comes off later.
    static void borrow_is_returned_to_the_owner() {
        for (const bool lift : {false, true}) {
            Crew& crew = *new Crew({.loans = 2048});
            const int32_t S = crew.shard_of(A);
            const auto p = crew.connect(P);
            const auto k = crew.key(S, "big");
            // Far more than a socket pair holds, so the send stays open until the peer reads.
            constexpr size_t kSize = 3'000'000;
            check(crew.ask(p, wire({"SETRANGE", k, std::to_string(kSize - 1), "b"})) == ":3000000\r\n",
                  "set");
            Crew::send(p, wire({"GET", k}));
            std::string got;
            for (int i = 0; i < 3; ++i) crew.round({P, A});
            auto& store = crew.server.shard(S).store();
            require(store.outstanding_borrows() == 1, "the reply borrows the value");
            crew.seal(S);
            crew.round({P, B});
            // Drain the socket only now: the send ends, and with it the borrow.
            for (int i = 0; i < 60; ++i) {
                got += Crew::receive(p);
                crew.round({P, A, B});
            }
            check(store.outstanding_borrows() == 1, "the pin came off a sealed shard");
            if (lift) {
                std::lock_guard lock(crew.server.shape_transition_mutex());
                check(crew.server.handoff_withdraw(), "the seal did not give way");
            } else {
                check(crew.settle(), "the handoff did not end");
            }
            crew.all(12);
            got += Crew::receive(p);
            check(store.outstanding_borrows() == 0, "a borrow was never returned");
            check(Crew::read(crew.stats().debts_held) > 0, "the pin was not held back");
            check(got == bulk(std::string(kSize - 1, '\0') + "b"), "the reply is damaged");
        }
    }

    // The four workers share a test clock only in this case. Otherwise descheduling
    // P after B answers can spend a whole new allowance before P checks it.
    static inline std::atomic<uint64_t> deadline_clock{};

    // K.L2: a worker that sits in a long command costs one lift, not the shard, and the next
    // attempt has twice the time.
    static void deadline_lifts_and_recovers() {
        Crew& crew = *new Crew;
        const int32_t S = crew.shard_of(A);
        const auto p = crew.connect(P);
        const auto k = crew.key(S, "k");
        std::string error;
        deadline_clock.store(now_ns());
        require(crew.server.handoff_install(uint64_t(S), B, error), "install");
        crew.round({B, C, P});
        crew.pass(A);
        require(crew.stage() == Stage::Seal, "the seal is open");
        const uint64_t allowance = crew.server.handoff_board().allowance();
        crew.pass(P);
        Crew::send(p, wire({"SET", k, "v"}));
        crew.pass(P);
        check(Crew::receive(p).empty(), "a frame passed the latch");
        const uint64_t before = crew.ios[P].handoff_desk().check;
        deadline_clock.store(before + 1);
        crew.pass(B);  // B answers late. The clock starts again for everybody.
        crew.pass(P);
        const uint64_t renewed = deadline_clock.load() + allowance;
        check(crew.stage() == Stage::Seal && crew.ios[P].handoff_desk().check == renewed,
              "an answer did not renew the deadline");
        deadline_clock.store(renewed);
        crew.pass(P);  // nobody else has moved since, and C is still in its long command
        check(crew.stage() == Stage::Idle && crew.lifted(shard_seal::Lift::Deadline) == 1,
              "the deadline did not lift the seal");
        check(crew.server.worker_of_shard(S) == A, "a lifted shard moved");
        crew.all(4);
        check(Crew::receive(p) == "+OK\r\n", "the held frame did not go on at the old owner");
        crew.check_custody("after a lift");
        require(crew.server.handoff_install(uint64_t(S), B, error), "install again");
        crew.round({B, C, P});
        crew.pass(A);
        check(crew.server.handoff_board().allowance() >= 2 * allowance,
              "the second attempt has no more time than the first");
        check(crew.settle() && crew.server.worker_of_shard(S) == B, "the second attempt failed");
    }

    // Answers, lifts and claims of an epoch that is over do nothing to the next one.
    static void old_epochs_are_dead() {
        Crew& crew = *new Crew;
        const int32_t S = crew.shard_of(A);
        crew.seal(S);
        const auto old = crew.server.handoff_word();
        crew.round({B, P});
        {
            std::lock_guard lock(crew.server.shape_transition_mutex());
            check(crew.server.handoff_withdraw(), "the seal did not give way");
        }
        crew.seal(S);
        const auto now = crew.server.handoff_word();
        require(now.epoch() == old.epoch() + 1, "a new epoch");
        // C's answer to the old seal, a deadline that still carries it, and the old giver's claim.
        crew.on(C, [&] { crew.server.handoff_answer(C, old, now_ns()); });
        crew.on(C, [&] { crew.server.handoff_answer(C, old, now_ns()); });
        check(Crew::read(crew.stats().stale_answers) == 2, "an old answer was counted");
        check(!crew.server.handoff_lift(old, shard_seal::Lift::Deadline, now_ns()), "an old lift won");
        crew.on(A, [&] {
            check(!crew.server.handoff_surrender(old, now_ns()), "an old claim won");
        });
        check(crew.server.router_.transfer_phase() == Router::TransferPhase::Idle,
              "a lost claim left the router prepared");
        crew.round({B, P, A}, 6);
        check(crew.stage() == Stage::Seal && crew.server.worker_of_shard(S) == A,
              "claimed without C's answer to this epoch");
        check(crew.settle() && crew.server.worker_of_shard(S) == B, "the handoff did not end");
        crew.check_custody("after a stale epoch");
    }

    // A boundary can withdraw a seal up to the claim and has to wait from then on.
    static void nothing_withdraws_a_claim() {
        Crew& crew = *new Crew;
        const int32_t S = crew.shard_of(A);
        auto withdraw = [&] {
            std::lock_guard lock(crew.server.shape_transition_mutex());
            return crew.server.handoff_withdraw();
        };
        crew.install(S, B);
        check(withdraw() && crew.lifted(shard_seal::Lift::Withdrawn) == 1, "a round did not give way");
        crew.all(2);
        crew.seal(S);
        for (int i = 0; i < 8 && crew.stage() == Stage::Seal; ++i) crew.round({P, C, B, A});
        require(crew.stage() == Stage::Adopt, "A has claimed, B has not looked");
        const auto word = crew.server.handoff_word();
        check(!withdraw() && !crew.server.handoff_lift(word, shard_seal::Lift::Deadline, now_ns()) &&
                  !crew.server.handoff_lift(word.at(Stage::Seal), shard_seal::Lift::Deadline, now_ns()),
              "a claimed shard was taken back");
        check(crew.server.handoff_claimed() && crew.server.placement_transition_active(),
              "a snapshot could start now");
        std::string error;
        check(!crew.server.handoff_install(uint64_t(crew.shard_of(C)), A, error),
              "a second handoff started");
        for (uint32_t tid = 0; tid < N; ++tid)
            for (Shard* shard : crew.server.thread(tid).shards())
                check(shard->id() != S, "the shard is in a list during its transfer");
        crew.pass(B);
        check(!crew.server.handoff_word().live() && withdraw(), "adoption does not end it");
        crew.all(2);
        crew.check_custody("after a claim");
    }

    // The final route step fails before the claim. Nothing has changed, and the next try works.
    static void a_failed_preparation_rolls_back() {
        Crew& crew = *new Crew;
        const int32_t S = crew.shard_of(A), X = crew.shard_of(C);
        Shard& other = crew.server.shard(X);
        crew.seal(S);
        require(crew.server.router_.begin_transfer(other.bucket_begin(), other.bucket_end(), C, P),
                "the router is busy");
        crew.round({P, C, B, A}, 6);
        check(!crew.server.handoff_word().live() && crew.lifted(shard_seal::Lift::Room) == 1,
              "the failure did not lift the seal");
        check(crew.server.worker_of_shard(S) == A && crew.moved() == 0, "it moved all the same");
        crew.server.router_.cancel_transfer();
        crew.all(2);
        crew.check_custody("after a failed preparation");
        crew.install(S, B);
        check(crew.settle() && crew.server.worker_of_shard(S) == B, "the next attempt failed");
    }

    // Each wait of the protocol ends with a ring. The workers here lie down for good: there is no
    // timer in this fixture.
    static void every_step_rings() {
        Crew& crew = *new Crew;
        const int32_t S = crew.shard_of(A);
        auto down = [&](uint32_t tid, const char* when) {
            require(crew.lie_down(tid), when);
        };
        for (uint32_t tid = 0; tid < N; ++tid) down(tid, "asleep before the round");
        crew.install(S, B);
        for (uint32_t tid = 0; tid < N; ++tid) check(crew.rung(tid), "the round rang nobody");
        crew.pass(A);
        down(A, "the giver sleeps before the last answer");
        crew.round({B, C});
        check(!crew.rung(A), "the giver was rung too early");
        down(A, "the giver sleeps again");
        crew.pass(P);
        check(crew.rung(A), "the last answer of the round rang nobody");
        for (uint32_t tid : {B, C, P}) down(tid, "asleep before the seal");
        crew.pass(A);
        require(crew.stage() == Stage::Seal, "the seal is open");
        for (uint32_t tid : {B, C, P}) check(crew.rung(tid), "the seal rang nobody");
        down(A, "the giver sleeps in the seal");
        crew.round({P, C});
        check(!crew.rung(A), "the giver was rung too early in the seal");
        down(A, "the giver sleeps again in the seal");
        crew.pass(B);
        check(crew.rung(A), "the last answer rang nobody");
        for (uint32_t tid : {B, C, P}) down(tid, "asleep before the claim");
        crew.pass(A);
        require(crew.stage() == Stage::Adopt, "claimed");
        check(crew.rung(B), "the claim rang nobody");
        check(!crew.rung(C), "the claim rang a peer");
        for (uint32_t tid : {A, C, P}) down(tid, "asleep before the adoption");
        crew.pass(B);
        for (uint32_t tid : {A, C, P}) check(crew.rung(tid), "the end rang nobody");
        crew.all(2);
        crew.seal(S, C);
        crew.round({A, C, P});
        for (uint32_t tid : {A, C, P}) down(tid, "asleep in the second seal");
        check(crew.server.handoff_lift(crew.server.handoff_word(), shard_seal::Lift::Deadline, now_ns()),
              "lift");
        for (uint32_t tid : {A, C, P}) check(crew.rung(tid), "the lift rang nobody");
        crew.all(2);
        crew.check_custody("after a night");
    }

    // The giver's last retired entry is still pinned by a reader that opened its window after it
    // had answered. The giver sleeps. The reader's own exit wakes it, without any traffic.
    static void last_reader_rings() {
        Crew& crew = *new Crew({.read_local = true});
        const int32_t S = crew.shard_of(A);
        const auto p = crew.connect(P);
        const auto k = crew.key(S, "k");
        check(crew.ask(p, wire({"SET", k, std::string(300, 'a')})) == "+OK\r\n", "set");
        crew.all(4);
        crew.install(S, B);
        crew.round({B, C, P});
        Crew::send(p, wire({"SET", k, std::string(500, 'b')}));
        crew.pass(A);
        require(crew.stage() == Stage::Seal, "the seal is open");
        crew.round({B, C});
        std::optional<ReadLocalScope> window;
        crew.on(C, [&] { window.emplace(crew.server.thread(C), crew.server); });
        crew.pass(P);  // the SET is posted in the pass that meets the seal
        crew.pass(A);  // it runs, and the old value is retired under C's window
        crew.pass(P);  // P answers
        crew.round({A, P}, 3);
        check(crew.stage() == Stage::Seal, "claimed while a reader pinned the shard's last entry");
        check(Crew::read(crew.stats().retire_waits) == 1, "the wait was not counted");
        require(crew.lie_down(A), "the giver sleeps on the reader");
        crew.on(C, [&] { window->close(); });
        check(crew.rung(A) && Crew::read(crew.stats().reader_wakes) == 1, "the reader rang nobody");
        crew.pass(A);
        check(crew.stage() == Stage::Adopt, "the giver did not go on");
        check(crew.settle() && crew.server.worker_of_shard(S) == B, "the handoff did not end");
        crew.all(2);
        check(Crew::receive(p) == "+OK\r\n", "the SET was lost");
        check(crew.ask(p, wire({"GET", k})) == bulk(std::string(500, 'b')), "the value changed");
        // The new owner retires through its own queue from now on.
        for (int i = 0; i < 20; ++i)
            check(crew.ask(p, wire({"SET", k, std::string(200 + i, 'c')})) == "+OK\r\n", "set at B");
        crew.check_custody("after a grace wait");
    }

    // The shard's upkeep: a flushed generation that still has to be taken apart, and a key whose
    // time is over. Once the giver has taken its positions it leaves both alone. What it retired
    // now would come back from the readers to a store that another worker owns. The new owner goes on.
    static void upkeep_moves_with_the_shard() {
        Crew& crew = *new Crew({.read_local = true});
        const int32_t S = crew.shard_of(A);
        const auto p = crew.connect(P);
        auto& store = crew.server.shard(S).store();
        constexpr size_t kKeys = 4000;
        std::string got;
        for (size_t i = 0; i < kKeys;) {
            std::string batch;
            for (size_t end = i + 50; i < end; ++i)
                batch += wire({"SET", crew.key(S, "f" + std::to_string(i) + "."), "x"});
            Crew::send(p, batch);
            for (int n = 0; n < 40 && got.size() < 5 * i; ++n) {
                crew.all();
                got += Crew::receive(p);
            }
        }
        require(got.size() == 5 * kKeys && store.size() == kKeys, "the keys are there");
        // A full FLUSH reply can now take enough maintenance turns to empty the
        // detached generation. Place the same owner work after the round instead,
        // while the seal is waiting for P and the giver still owns the shard.
        crew.seal(S);
        crew.round({B, C});
        std::optional<ReadLocalScope> window;
        crew.on(C, [&] { window.emplace(crew.server.thread(C), crew.server); });
        const auto brief = crew.key(S, "brief.");
        crew.on(A, [&] {
            store.detach_flush(-1, false);  // FLUSHALL ASYNC with no post-cut writes
            const Slice key(brief);
            auto* value = store.make_set_string(key, Slice("x"), now_realtime_ms() + 100);
            require(value && store.insert(FlatStore::hash_key(key), value) == FlatStore::InsertResult::Inserted,
                    "the expiring key is installed");
            crew.server.shard(S).publish_size();
        });
        crew.pass(A);  // P has not answered: the giver still looks after the shard
        crew.pass(P);
        crew.pass(A, 3);
        check(crew.stage() == Stage::Seal, "claimed over entries that a reader pins");
        require(crew.server.handoff_frozen(A) == &crew.server.shard(S) && store.reclaim_due() > 100 &&
                    store.size() == 1, "the positions are taken, and there is upkeep left");
        const auto due = store.reclaim_due();
        auto retired = [&] {
            uint64_t total = 0;
            crew.on(A, [&] { total = crew.owners[A].handoff_retired_total(); });
            return total;
        };
        const uint64_t position = retired();
        ::usleep(120000);
        crew.pass(A, 5);
        check(retired() == position, "entries of the shard were retired behind the position");
        check(store.reclaim_due() == due, "the giver went on with the flushed generation");
        check(store.size() == 1, "the giver expired a key of a shard that it is about to give away");
        crew.on(A, [&] {
            const uint64_t now = now_ns();
            check(crew.ios[A].idle_deadline_ns(now) > now, "a key that it may not expire keeps it awake");
        });
        crew.on(C, [&] { window->close(); });
        check(crew.settle() && crew.server.worker_of_shard(S) == B, "the handoff did not end");
        for (int i = 0; i < 400 && (store.reclaim_due() || store.size()); ++i) crew.all();
        check(!store.reclaim_due() && !store.size(), "the new owner did not finish the upkeep");
        check(crew.ask(p, wire({"DBSIZE", "NOW"})) == ":0\r\n", "keys are left");
        // Check both wire replies on the new owner independently of the timing of cleanup.
        check(crew.ask(p, wire({"SET", brief, "x", "PX", "100"})) == "+OK\r\n", "set");
        check(crew.ask(p, wire({"FLUSHALL", "ASYNC"})) == "+OK\r\n", "flush");
        check(crew.ask(p, wire({"DBSIZE", "NOW"})) == ":0\r\n", "the new owner flushed the key");
        crew.check_custody("after a flush");
    }

    // A BLPOP that registers under the seal. Once it is parked it holds nothing, and nobody else has a
    // reason to tell its IO, which is asleep by then.
    static void a_late_waiter_rings() {
        Crew& crew = *new Crew;
        const int32_t S = crew.shard_of(A);
        const auto p = crew.connect(P), c = crew.connect(C);
        const auto q = crew.key(S, "q");
        crew.install(S, B);
        crew.round({B, C, P});
        Crew::send(p, wire({"BLPOP", q, "0"}));
        crew.pass(A);
        require(crew.stage() == Stage::Seal, "the seal is open");
        crew.pass(P);  // posts it in the pass that meets the seal
        const auto& answered = crew.ios[P].handoff_desk().answered;
        require(!answered, "the BLPOP is on its way");
        for (int i = 0; i < 6 && !answered; ++i) {
            require(crew.lie_down(P), "P sleeps on its BLPOP");
            crew.pass(A, 4);  // the probe finds nothing, and the owner registers the waiter
            if (!crew.rung(P)) break;
            crew.pass(P);
        }
        check(answered, "nobody told P that its BLPOP is parked");
        check(crew.server.blocking_waiters() == 1, "it is not parked");
        check(crew.settle() && crew.server.worker_of_shard(S) == B, "the handoff did not end");
        check(crew.ask(c, wire({"RPUSH", q, "v"})) == ":1\r\n", "push");
        std::string got;
        check(crew.soon([&] { return !(got += Crew::receive(p)).empty(); }) &&
                  got == "*2\r\n" + bulk(q) + bulk("v"), "the waiter was not served by the new owner");
    }

    // A move that was on its way when the seal opened finds its element gone. It goes back to its
    // place in the queue. That is no work on the shard, and the next element reaches the new owner.
    static void a_returned_move_waits_again() {
        Crew& crew = *new Crew;
        const int32_t S = crew.shard_of(A), X = crew.shard_of(C);
        const auto waiter = crew.connect(P), other = crew.connect(C);
        const auto sk = crew.key(S, "s"), xk = crew.key(X, "x");
        Crew::send(waiter, wire({"BLMOVE", xk, sk, "LEFT", "RIGHT", "0"}));
        crew.all(6);
        require(crew.server.blocking_waiters() == 1, "the command is parked");
        crew.install(S, B);
        // C and P answer the round on the two passes below. A second pass before A
        // runs would test the round deadline instead of the move meeting the seal.
        crew.pass(B);
        Crew::send(other, wire({"RPUSH", xk, "gone"}) + wire({"LPOP", xk}));
        crew.pass(C);  // the push wakes the move, and the pop is faster
        crew.pass(P);  // the notice brings the waiting connection back into the walk
        crew.pass(A);
        require(crew.stage() == Stage::Seal, "the seal is open");
        crew.pass(P);  // the move starts in the very pass that meets the seal
        check(!crew.ios[P].handoff_desk().answered, "P answered with a move on its way");
        crew.round({C, A, P}, 5);  // both halves run, find nothing and hand the move back
        check(crew.ios[P].handoff_desk().answered, "a returned move held the answer back");
        check(crew.stage() == Stage::Seal, "claimed without B's answer");
        check(crew.settle() && crew.server.worker_of_shard(S) == B, "the handoff did not end");
        crew.all(4);
        check(Crew::receive(other) == ":1\r\n" + bulk("gone"), "the pop did not get the element");
        check(Crew::receive(waiter).empty() && crew.server.blocking_waiters() == 1,
              "the wait ended without an element");
        check(crew.ask(other, wire({"RPUSH", xk, "kept"})) == ":1\r\n", "push");
        crew.all(8);
        check(Crew::receive(waiter) == bulk("kept"), "the returned move was not served");
        check(crew.ask(other, wire({"LRANGE", sk, "0", "-1"})) == "*1\r\n" + bulk("kept"),
              "the element did not arrive");
        check(crew.soon([&] { return crew.server.blocking_waiters() == 0; }), "a waiter is left over");
    }

    // A frame that was refused for room waits in the ordered line. A seal can stop it there, and it
    // keeps its place. If its own worker ends the seal, nobody rings that worker again: the next
    // pass has to start the frame.
    static void the_line_goes_on_after_a_seal() {
        Crew& crew = *new Crew;
        const int32_t S = crew.shard_of(A);
        int32_t second = -1;
        for (Shard* shard : crew.server.thread(A).shards())
            if (shard->id() != S) second = shard->id();
        const auto other = crew.key(second, "o"), mine = crew.key(S, "k");
        auto room = [&] {
            uint32_t free = 0;
            crew.on(P, [&] { free = crew.server.thread(A).task_free_slots(P); });
            return free;
        };
        std::string batch;
        for (int i = 0; i < 64; ++i) batch += wire({"GET", other});
        std::vector<Peer> crowd;
        while (room()) {  // reads of A's other shard fill the lane from P to A
            require(crowd.size() < 64, "the lane is full");
            crowd.push_back(crew.connect(P));
            Crew::send(crowd.back(), batch);
            crew.pass(P, 3);
        }
        const auto late = crew.connect(P);
        Crew::send(late, wire({"GET", mine}));
        crew.pass(P, 2);
        auto& line = crew.ios[P].capacity_waiters_;
        require(!line.empty() && line.back().client == late.client, "the read waits in line");
        crew.install(S, P);
        crew.round({B, C, P});
        crew.on(A, [&] { (void)crew.ios[A].handoff_pass(); });  // its tail alone: the lane stays full
        require(crew.stage() == Stage::Seal, "the seal is open");
        crew.pass(P);
        crew.round({A, P}, 12);  // there is room again, and the line moves
        check(crew.ios[P].handoff_desk().answered, "reads of another shard held the answer back");
        check(Crew::read(crew.stats().frames_held) > 0 && line.size() == 1 &&
                  line.back().client == late.client, "the held frame lost its place");
        crew.round({B, C});
        for (int i = 0; i < 8 && crew.stage() == Stage::Seal; ++i) crew.pass(A);
        require(crew.stage() == Stage::Adopt, "A has claimed");
        crew.pass(P);  // P takes the shard at its tail, and passes once more because of that
        crew.pass(P);
        check(line.empty(), "the frame is still in line, and nothing wakes its worker");
        crew.all(4);
        check(Crew::receive(late) == "$-1\r\n", "the held read was lost");
        crew.check_custody("after a held line");
    }

    // appendfsync always. A write has run and waits for the disk alone, so it holds no shard back.
    // Its IO sleeps in the seal and has to hear of that now, not when the record is on the disk.
    static void a_wait_for_the_log_holds_nothing() {
        Crew& crew = *new Crew({.log = true, .always = true});
        const int32_t S = crew.shard_of(A);
        const auto client = crew.connect(B);
        const auto k = crew.key(S, "k");
        crew.all(3);
        crew.install(S, C);
        crew.round({B, C, P});
        Crew::send(client, wire({"SET", k, "v"}));
        crew.pass(A);
        require(crew.stage() == Stage::Seal, "the seal is open");
        crew.writer_runs = false;
        crew.pass(B);  // posts the SET and latches
        require(!crew.ios[B].handoff_desk().answered, "the SET is on its way");
        require(crew.lie_down(B), "B sleeps on its SET");
        crew.pass(A);  // it runs
        check(crew.rung(B), "nobody told B that its SET waits for the log only");
        crew.pass(B);
        check(crew.ios[B].handoff_desk().answered, "a wait for the log held the answer back");
        check(Crew::receive(client).empty(), "the reply left before its record was on the disk");
        crew.round({C, P});
        crew.pass(A, 3);
        check(crew.stage() == Stage::Seal && crew.server.worker_of_shard(S) == A,
              "claimed before the writer had taken the record");
        crew.writer_runs = true;
        check(crew.settle() && crew.server.worker_of_shard(S) == C, "the handoff did not end");
        std::string got;
        check(crew.soon([&] { return !(got += Crew::receive(client)).empty(); }) && got == "+OK\r\n",
              "the reply was lost");
        std::filesystem::remove_all(crew.log_dir);
    }

    // A loan is owed to the sealed shard, and CONFIG SET zc-min 0 comes under the seal. Neither waits
    // for the client that does not read (they once waited for each other until the deadline): the
    // shard moves, the loan comes back to its new owner, and the next CONFIG that finds none out
    // frees the return channels. A handoff then has to do without them.
    static void loans_go_off_under_a_seal() {
        Crew& crew = *new Crew({.loans = 2048});
        const int32_t S = crew.shard_of(A);
        const auto p = crew.connect(P), c = crew.connect(C);
        const auto k = crew.key(S, "big"), small = crew.key(S, "small");
        constexpr size_t kSize = 3'000'000;
        check(crew.ask(p, wire({"SETRANGE", k, std::to_string(kSize - 1), "b"})) == ":3000000\r\n", "set");
        check(crew.ask(p, wire({"SET", small, "v"})) == "+OK\r\n", "set");
        Crew::send(p, wire({"GET", k}));
        for (int i = 0; i < 3; ++i) crew.round({P, A});
        auto& store = crew.server.shard(S).store();
        require(store.outstanding_borrows() == 1, "the reply borrows the value");
        auto mesh = [&] {
            size_t bytes = 0;
            for (uint32_t tid = 0; tid < N; ++tid) bytes += crew.server.thread(tid).mesh_reserved_bytes();
            return bytes;
        };
        const size_t with_channels = mesh();
        crew.seal(S);
        crew.round({P, B});
        Crew::send(c, wire({"CONFIG", "SET", "zc-min", "0"}));
        check(crew.settle() && crew.server.worker_of_shard(S) == B, "a loan that is out held the handoff up");
        check(Crew::receive(c) == "+OK\r\n", "CONFIG waited for a reader");
        check(store.outstanding_borrows() == 1 && mesh() == with_channels,
              "a loan is out and its way back is gone");
        std::string got;
        for (int i = 0; i < 60; ++i) {
            got += Crew::receive(p);
            crew.all();
        }
        check(got == bulk(std::string(kSize - 1, '\0') + "b"), "the reply is damaged");
        check(store.outstanding_borrows() == 0, "the loan did not come back to the new owner");
        // The next CONFIG that finds no loan out frees the way back.
        check(crew.ask(c, wire({"CONFIG", "SET", "zc-min", "0"})) == "+OK\r\n", "CONFIG again");
        crew.all(4);
        check(mesh() < with_channels, "the return channels are still there");
        crew.install(S, A);
        check(crew.settle() && crew.server.worker_of_shard(S) == A, "no handoff without the channels");
        check(crew.ask(p, wire({"GET", small})) == bulk("v"), "the value changed");
        crew.check_custody("after loans went off");
    }

    // A waiter's client dies while nobody holds the shard. The mark is made on the shard and the
    // ring goes to the new owner, who looks again when it takes the shard.
    static void readiness_races_adoption() {
        Crew& crew = *new Crew;
        const int32_t S = crew.shard_of(A);
        const auto p = crew.connect(P);
        Crew::send(p, wire({"BLPOP", crew.key(S, "q"), "0"}));
        crew.all(6);
        require(crew.server.blocking_waiters() == 1 && crew.server.shard(S).has_blocking_waiters(),
                "parked on the shard");
        crew.seal(S);
        for (int i = 0; i < 8 && crew.stage() == Stage::Seal; ++i) crew.round({P, C, B, A});
        require(crew.stage() == Stage::Adopt, "between the owners");
        ::close(p.fd);
        crew.round({P, A, C}, 4);
        check(crew.server.shard(S).has_blocking_waiters(), "the registry changed without an owner");
        crew.pass(B);
        crew.all(12);
        check(!crew.server.shard(S).has_blocking_waiters() && crew.server.blocking_waiters() == 0,
              "the dead waiter is still registered");
        check(crew.gone(p), "the client was not freed");
        // And an ordinary waiter that moved with the shard is served there.
        const auto q = crew.connect(P), r = crew.connect(C);
        const auto list = crew.key(S, "r");
        Crew::send(q, wire({"BLPOP", list, "0"}));
        crew.all(6);
        crew.install(S, C);
        check(crew.settle() && crew.server.worker_of_shard(S) == C, "the second move");
        check(crew.ask(r, wire({"RPUSH", list, "z"})) == ":1\r\n", "push");
        crew.all(6);
        check(Crew::receive(q) == "*2\r\n" + bulk(list) + bulk("z"), "the moved waiter was not served");
    }

    // K.R2: work that S3 holds for the shard is served first, no claim passes it, and the
    // preference ends with the seal.
    static void held_work_binds_the_seal() {
        for (const bool lift : {false, true}) {
            Crew& crew = *new Crew({.reorder = true});
            const int32_t S = crew.shard_of(A);
            int32_t second = -1;
            for (Shard* shard : crew.server.thread(A).shards())
                if (shard->id() != S) second = shard->id();
            require(second >= 0, "A owns two shards");
            const auto p = crew.connect(P), q = crew.connect(P);
            auto& held = *crew.server.held_owner(A);
            check(held.preferred_shard == -1, "a preference without a seal");
            crew.install(S, B);
            crew.round({B, C, P});
            Crew::send(q, wire({"GET", crew.key(second, "other")}));
            Crew::send(p, wire({"GET", crew.key(S, "held")}));
            crew.pass(A);
            require(crew.stage() == Stage::Seal, "the seal is open");
            crew.pass(P);
            std::vector<Task> tasks;
            crew.on(A, [&] {
                (void)crew.server.thread(A).drain_tasks_unmasked([&](Task t) { tasks.push_back(t); });
                for (Task t : tasks) {  // as the S3 batch does for late classes
                    if (t.shard < 0) t.shard = t.client->rob().at(t.op_id).shard;
                    held.push(t, now_ns());
                }
            });
            require(tasks.size() == 2 && held.size == 2, "S3 holds both reads");
            check(held.preferred_shard == S, "the seal did not reach S3");
            const unsigned first = held.preferred(UINT64_MAX);
            check(first != r7::kHeldNil && held.queue[first].task.shard == S &&
                      held.queue[held.head].task.shard == second,
                  "S3 would serve the other shard first");
            check(crew.owners[A].handoff_residue(S), "the claim does not see held work");
            for (int i = 0; i < 4; ++i) crew.round({B, C, P, A});
            check(crew.stage() == Stage::Seal, "claimed past held work");
            if (lift) {
                std::lock_guard lock(crew.server.shape_transition_mutex());
                check(crew.server.handoff_withdraw(), "the seal did not give way");
            }
            crew.on(A, [&] {
                while (held.size) {
                    const auto entry = held.take(0);
                    Task t = entry.task;
                    t.shard = -1;
                    require(crew.server.thread(A).post_task(A, t, crew.ios[A].ring_,
                                                            crew.server.thread(A).sig()), "requeue");
                }
            });
            check(crew.settle(), "the handoff did not end");
            crew.all(4);
            check(crew.server.worker_of_shard(S) == (lift ? A : B), "wrong owner");
            check(held.preferred_shard == -1, "the preference outlived the seal");
            check(Crew::receive(p) == "$-1\r\n" && Crew::receive(q) == "$-1\r\n", "a read was lost");
        }
    }

    // O.P01 + C.C13. C's channel to the log writer lies behind A's. A shard goes from C to A while
    // the writer has not yet taken C's records. Without the fence the writer would meet A's record
    // first, and a replay would end with the old value.
    static void the_log_keeps_its_order() {
        Crew& crew = *new Crew({.log = true});
        const int32_t S = crew.shard_of(C);
        const auto client = crew.connect(B);
        const auto k = crew.key(S, "k");
        const std::string first = "the-first-value", second = "the-second-value";
        crew.all(3);
        // The round is over, the writer stops, and B posts one more write in the very pass in
        // which it meets the seal: the giver logs it after its last look at the writer.
        auto write_behind_the_round = [&](uint32_t from, uint32_t to, const std::string& value) {
            crew.install(S, to);
            for (uint32_t tid = 0; tid < N; ++tid)
                if (tid != from) crew.pass(tid);
            Crew::send(client, wire({"SET", k, value}));
            crew.pass(from);
            require(crew.stage() == Stage::Seal, "the seal is open");
            crew.writer_runs = false;
            crew.pass(B);
            for (int i = 0; i < 12; ++i) crew.all();
            require(crew.server.shard(S).store().size() == 1, "the write has run");
        };
        write_behind_the_round(C, A, first);
        const bool held = crew.stage() == Stage::Seal && crew.server.worker_of_shard(S) == C;
        check(held, "claimed before the writer had taken the shard's last record");
        check(Crew::read(crew.stats().log_waits) == 1, "the wait was not counted");
        if (held) {
            require(crew.lie_down(C), "the giver sleeps on the writer");
            crew.writer_runs = true;
            crew.pass(P);
            check(crew.rung(C) && Crew::read(crew.stats().log_wakes) == 1, "the writer rang nobody");
            check(crew.settle() && crew.server.worker_of_shard(S) == A, "the handoff did not end");
            crew.writer_runs = false;
        }
        Crew::send(client, wire({"SET", k, second}));
        crew.all(6);
        crew.writer_runs = true;
        std::string replies, bytes;
        (void)crew.soon([&] {  // the writes themselves complete on the writer's ring
            replies += Crew::receive(client);
            bytes.clear();
            for (const auto& entry : std::filesystem::recursive_directory_iterator(crew.log_dir)) {
                if (!entry.is_regular_file()) continue;
                std::ifstream file(entry.path(), std::ios::binary);
                bytes.append(std::istreambuf_iterator<char>(file), {});
            }
            return replies.size() >= 10 && bytes.find(second) != std::string::npos;
        });
        check(replies == "+OK\r\n+OK\r\n", "a reply was lost");
        const auto one = bytes.find(first), two = bytes.find(second);
        check(one != std::string::npos && two != std::string::npos && one < two,
              "the records of one key are in the file in the wrong order");
        // A log that closes while the giver waits for it: the shard stays, the failure stays.
        write_behind_the_round(A, C, "third");
        check(crew.stage() == Stage::Seal, "the giver does not wait for the writer");
        crew.on(P, [&] { crew.server.aof().fail("injected by v13_c1p_unit"); });
        crew.all(3);
        check(!crew.server.handoff_word().live() && crew.lifted(shard_seal::Lift::Log) == 1 &&
                  crew.server.worker_of_shard(S) == A && crew.server.aof().failed(),
              "a closed log did not lift the seal");
        std::string error;
        check(!crew.server.handoff_install(uint64_t(S), C, error) &&
                  error.find("append only file") != std::string::npos,
              "a handoff started behind a closed log");
        crew.check_custody("after a closed log");
        std::filesystem::remove_all(crew.log_dir);
    }

    // CONFIG and tracking change between the claim and the adoption. The shard gets the new state.
    static void configuration_races_adoption() {
        Crew& crew = *new Crew;
        const int32_t S = crew.shard_of(A);
        crew.seal(S);
        for (int i = 0; i < 8 && crew.stage() == Stage::Seal; ++i) crew.round({P, C, B, A});
        require(crew.stage() == Stage::Adopt, "between the owners");
        crew.server.set_notify_events(NOTIFY_KEYSPACE | NOTIFY_GENERIC);
        crew.server.climon_tracking_added();
        crew.pass(B);
        check((crew.server.shard(S).notify_mask() & (NOTIFY_KEYSPACE | NOTIFY_GENERIC | NOTIFY_TRACKING)) ==
                  (NOTIFY_KEYSPACE | NOTIFY_GENERIC | NOTIFY_TRACKING),
              "the shard was adopted with an old configuration");
        crew.server.set_notify_events(0);
        crew.server.climon_tracking_removed();
        crew.all(3);
        check(crew.server.shard(S).notify_mask() == 0, "later changes do not reach the shard");
    }
};
}  // namespace tomo

extern "C" int __real_clock_gettime(clockid_t, timespec*);
extern "C" int __wrap_clock_gettime(clockid_t id, timespec* ts) {
    const auto now = tomo::CoreConcurrencyTest::deadline_clock.load();
    if (id != CLOCK_MONOTONIC || !now) return __real_clock_gettime(id, ts);
    ts->tv_sec = now / 1000000000;
    ts->tv_nsec = now % 1000000000;
    return 0;
}

int main(int argc, char** argv) {
    using T = tomo::CoreConcurrencyTest;
    const std::pair<const char*, void (*)()> cases[] = {
        {"moves-everything", T::moves_everything},
        {"frames-wait", T::frames_wait},
        {"unfinished-work", T::unfinished_work_counts},
        {"L.W06-parked-commands", T::parked_commands_resume_later},
        {"watch-debt", T::watch_is_removed_by_the_owner},
        {"borrow-debt", T::borrow_is_returned_to_the_owner},
        {"K.L2-deadline", T::deadline_lifts_and_recovers},
        {"old-epochs", T::old_epochs_are_dead},
        {"claim-is-final", T::nothing_withdraws_a_claim},
        {"failed-preparation", T::a_failed_preparation_rolls_back},
        {"every-ring", T::every_step_rings},
        {"last-reader", T::last_reader_rings},
        {"upkeep", T::upkeep_moves_with_the_shard},
        {"late-waiter", T::a_late_waiter_rings},
        {"returned-move", T::a_returned_move_waits_again},
        {"held-line", T::the_line_goes_on_after_a_seal},
        {"log-only-wait", T::a_wait_for_the_log_holds_nothing},
        {"loans-off", T::loans_go_off_under_a_seal},
        {"readiness", T::readiness_races_adoption},
        {"K.R2-held-work", T::held_work_binds_the_seal},
        {"O.P01-log-order", T::the_log_keeps_its_order},
        {"configuration", T::configuration_races_adoption},
    };
    unsigned bad = 0, ran = 0;
    for (const auto& [name, body] : cases) {
        if (argc > 1 && std::string(argv[1]) != name) continue;
        ++ran;
        std::fflush(stdout);
        const pid_t child = ::fork();
        if (!child) {
            ::alarm(60);
            if (!tomo::command_registry_init(true)) std::_Exit(2);
            body();
            std::fflush(stdout);
            std::_Exit(T::failures ? 1 : 0);
        }
        int status = 0;
        if (child < 0 || ::waitpid(child, &status, 0) != child) return 2;
        const bool ok = WIFEXITED(status) && !WEXITSTATUS(status);
        std::printf("%s %s", ok ? "PASS" : "FAIL", name);
        if (WIFSIGNALED(status)) std::printf(" signal %d", WTERMSIG(status));
        std::printf("\n");
        bad += !ok;
    }
    std::printf("v13_c1p_unit: %s %u of %u cases failed\n", bad || !ran ? "FAIL" : "PASS", bad, ran);
    return bad || !ran;
}
