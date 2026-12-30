// Real Lua hook + restricted IoLoop pass. No sockets, listener, ring or workers.
// The only transport substitutions are syscall boundaries; RESP/ROB/handlers/WB are production.
#ifdef SCRIPTBUSY_CONTROL_HEADER
#include SCRIPTBUSY_CONTROL_HEADER
#else
#include "src/core/io_loop.h"
#endif
#include <csignal>
#include <map>
#include <sys/uio.h>

using namespace tomo;
static std::map<int, std::string> wire;
static unsigned receive_calls = 0;
static bool fail_send = false;
static unsigned* taskrun_tail = nullptr;
static unsigned taskrun_enters = 0;
extern "C" int __wrap_io_uring_submit_and_get_events(io_uring*) noexcept {
    ++taskrun_enters;
    if (taskrun_tail && !*taskrun_tail) *taskrun_tail = 3;
    return 0;
}
extern "C" int __wrap_io_uring_submit(io_uring*) noexcept { return 0; }
extern "C" ssize_t __wrap_send(int fd, const void* p, size_t n, int) {
    if (fail_send) { errno = EPIPE; return -1; }
    wire[fd].append(static_cast<const char*>(p), n);
    return static_cast<ssize_t>(n);
}
extern "C" ssize_t __wrap_sendmsg(int fd, const msghdr* message, int) {
    ssize_t total = 0;
    for (size_t i = 0; i != message->msg_iovlen; ++i) {
        const auto& v = message->msg_iov[i];
        wire[fd].append(static_cast<const char*>(v.iov_base), v.iov_len);
        total += v.iov_len;
    }
    return total;
}
extern "C" ssize_t __wrap_recv(int, void*, size_t, int) { ++receive_calls; errno = EAGAIN; return -1; }
extern "C" int __wrap_epoll_wait(int, epoll_event*, int, int) { return 0; }
extern "C" int __wrap_epoll_ctl(int, int, int, epoll_event*) { return 0; }
static void check(bool condition, const char* message) {
    if (!condition) { std::fprintf(stderr, "FAIL scriptbusy: %s\n", message); std::_Exit(1); }
}
static std::string frame(std::initializer_list<std::string> args) {
    std::string result = "*" + std::to_string(args.size()) + "\r\n";
    for (const auto& arg : args)
        result += "$" + std::to_string(arg.size()) + "\r\n" + arg + "\r\n";
    return result;
}
static void append(Client& c, const std::string& input) {
    size_t available = 0;
    char* dst = c.read_space(input.size(), available, c.rob().quiesced());
    check(dst && available >= input.size(), "input capacity");
    std::memcpy(dst, input.data(), input.size());
    c.commit_read(input.size());
}
static Op* issue(Client& c) {
    Op* op = c.rob().acquire<false>(c.op_route_flags());
    check(op, "issue slot");
    uint32_t pos = c.rpos();
    const char* error = nullptr;
    check(resp_parse_limited(c.rbuf(), c.rlen(), pos, *op, &error, 1024 * 1024,
                             512ull * 1024 * 1024) == ParseResult::Ok, "issue RESP");
    op->spec = command_lookup(op->cmd_name());
    check(op->spec, "issue registry");
    c.advance_parse(pos - c.rpos());
    op->state.store(OpState::Issued, std::memory_order_release);
    c.rob().publish();
    return op;
}
static void local(Server& server, const std::string& input) {
    Client client(-1);
    append(client, input);
    Op* op = issue(client);
    op->spec->handler(server.shard(0), *op);
    check(!op->reply.size() || op->reply.data()[0] != '-', "setup handler");
    op->state.store(OpState::Done, std::memory_order_release);
    client.rob().drain([](Op&) {});
}

namespace tomo {
// The in-memory IO harness has no executor loop. D-W2 refreshes the
// key-miss flag on the bound executor even for a post-script PING.
struct CoreConcurrencyTest {
    static void bind(IoLoop& io, FusedExLoop& executor) {
        executor.srv_ = io.srv_;
        executor.self_ = io.self_;
        executor.read_local_.impl = std::make_unique<ReadLocalExImpl>();
        io.bind_fused_executor(&executor);
    }
};
struct ScriptBusyTest {
    Server server;
    FusedExLoop executor;
    IoLoop io;
    Client script{101}, killer{102}, helper{103};
    uint32_t worker = 0;
    static constexpr const char* eval_busy = "-BUSY Redis is busy running a script. You can only call SCRIPT KILL or SHUTDOWN NOSAVE.\r\n";
    static constexpr const char* function_busy = "-BUSY Redis is busy running a script. You can only call FUNCTION KILL or SHUTDOWN NOSAVE.\r\n";
    ScriptBusyTest(bool fused, bool read_local, bool reorder) {
        Config cfg;
        cfg.shards = 16;
        cfg.databases = 1;

        cfg.key_lb = cfg.client_lb = 0;
        cfg.save.clear();
        cfg.net_io = NetIoEngine::Epoll;
        cfg.thread_mode = ThreadMode::Fused;
        cfg.read_local = read_local;
        cfg.reorder = reorder;
        check(server.prepare_boot(cfg) && server.init(cfg), "serverless setup");
        command_bind_server(&server);
        std::string error;
        check(acl_initialize(server, cfg, error), "ACL setup");
        worker = server.placement().ifid_threads().front();
        io.srv_ = &server;
        io.self_ = &server.thread(worker);
        if (read_local) CoreConcurrencyTest::bind(io, executor);
        io.epoll_ = true;
        // Mirror B4's IO setup before producing a reserved UNIX handoff.
        for (Client* c : {&script, &killer, &helper}) {
            c->set_id(c->fd());
            c->set_ifid_thread(worker);
            c->set_authenticated(true);
            c->set_recv_armed(true);
            io.self_->add_client(c);
            c->set_wb_slot(io.self_->assign_wb_slot(c));
        }
        io.wb_.bind(&io.ring_, nullptr, [](void*, int32_t, const char*) { check(false, "no borrowed replies"); },
                    nullptr, [](void*, Client&, Op&) { check(false, "no retirement callbacks"); },
                    server.client_obuf_armed_ptr(), nullptr, [](void*, Client&) { return false; },
                    &io.cached_now_s_, &io.self_->sig());
        script_bind_worker(worker);
        script_bind_busy_pass(&io, [](void* raw, Op* op, bool function, uint64_t generation) {
            static_cast<IoLoop*>(raw)->script_busy_connections<true>(op, function, generation);
        });
        server.set_script_time_limit(1);
        wire.clear();
    }
    ~ScriptBusyTest() {
        script_bind_busy_pass(nullptr, nullptr);
        script_bind_worker(128);
        for (Client* c : {&script, &killer, &helper}) {
            for (auto id = c->rob().flush_id(); id != c->rob().dispatch_id(); ++id)
                c->rob().at(id).state.store(OpState::Done, std::memory_order_release);
            c->rob().drain([](Op&) {});
        }
        io.self_->clients().clear();
    }
    void run(const char* kind, const char* scenario) {
        const bool function = std::string(kind) == "function";
        const bool behind = std::string(scenario) == "behind";
        const bool full = std::string(scenario) == "full";
        const bool written = std::string(scenario) == "written";
        const bool shutdown = std::string(scenario) == "shutdown";
        const bool remote = std::string(scenario) == "remote";
        if (std::string(scenario) != "taskrun") {
            g_ring_epoll_mode = true;
            check(io.ring_.init(8), "epoll service mailbox");
        }
        if (std::string(scenario) == "taskrun") {
            // Mock liburing's syscall boundary: CQEs exist only after GETEVENTS.
            // The production Ring drains real CQ/SQ layouts, without kernel setup.
            unsigned cq_head = 0, cq_tail = 0, sq_head = 0, sq_flags = 0, mask = 7, entries = 8;
            io_uring_cqe cqes[8]{};
            io_uring_sqe sqes[8]{};
            auto* ring = io.ring_.raw();
            ring->flags = IORING_SETUP_DEFER_TASKRUN;
            ring->cq.khead = &cq_head;
            ring->cq.ktail = &cq_tail;
            ring->cq.kring_mask = &mask;
            ring->cq.kring_entries = &entries;
            ring->cq.ring_mask = mask;
            ring->cq.ring_entries = entries;
            ring->cq.cqes = cqes;
            ring->sq.khead = &sq_head;
            ring->sq.kflags = &sq_flags;
            ring->sq.kring_mask = &mask;
            ring->sq.kring_entries = &entries;
            ring->sq.ring_mask = mask;
            ring->sq.ring_entries = entries;
            ring->sq.sqes = sqes;
            append(script, frame({"EVAL", "while true do end", "0"}));
            Op* carrier = issue(script);
            const auto kill = frame({"SCRIPT", "KILL"});
            size_t available = 0;
            char* dst = killer.read_space(kRbufInitial, available, true);
            check(dst && available >= kill.size(), "mock kernel receive capacity");
            std::memcpy(dst, kill.data(), kill.size());
            cqes[0].user_data = ur_tag(UrKind::Recv, &killer);
            cqes[0].res = kill.size();
            cqes[1].user_data = ur_tag(UrKind::Recv, &script);
            cqes[1].res = 1;
            cqes[2].user_data = ur_tag(UrKind::AofIo, nullptr);
            cqes[2].res = 0;
            const auto generation = (now_ns() - 2000000) & ~uint64_t(7);
            server.script_publish(worker, generation, false);
            taskrun_tail = &cq_tail;
            taskrun_enters = 0;
            io.script_busy_connections<false>(carrier, false, generation);
            if (!(taskrun_enters >= 2 && server.script_requested(worker)))
                std::fprintf(stderr, "taskrun diagnostic: enters=%u cq=%u/%u sq=%u cursor=%u/%u rob=%u closing=%d busy=%u requested=%d\n",
                             taskrun_enters, cq_head, cq_tail, ring->sq.sqe_tail,
                             killer.rpos(), killer.rlen(), killer.rob().in_flight(), killer.closing(),
                             server.script_busy_count(), server.script_requested(worker));
            check(taskrun_enters >= 2 && server.script_requested(worker),
                  "taskrun entry makes a same-thread KILL visible");
            check(ring->sq.sqe_tail >= 1 && sqes[0].opcode == IORING_OP_SEND &&
                  std::string(reinterpret_cast<const char*>(sqes[0].addr), sqes[0].len) == "+OK\r\n",
                  "uring pass retires and submits the fresh kill reply");
            unsigned origin = 0, controls = 0;
            io.ring_.for_each_cqe([&](io_uring_cqe* cqe) {
                origin += cqe->user_data == ur_tag(UrKind::Recv, &script);
                controls += ur_kind(cqe->user_data) == UrKind::AofIo;
            });
            check(origin == 1 && controls == 1 && cq_head == cq_tail && script.recv_armed(),
                  "uring pass preserves original-client and control CQEs exactly once");
            server.script_unpublish(worker);
            killer.set_send_inflight(false);
            killer.set_recv_armed(false);
            taskrun_tail = nullptr;
            *ring = {};
            return;
        }
        if (std::string(scenario) == "reply") {
            // Recreate an ordinary parser's unconsumed SKIP receipt after owner
            // publication refused. Re-parsing BUSY must not consume SKIP twice.
            auto& state = io.climon_conn_get(&killer);
            state.reply_mode = IoLoop::kClimonReplySkipNow;
            state.gate_op_id = killer.rob().dispatch_id();
            state.gate_reply_skip = true;
            io.climon_armed_cached_ = Server::kClimonReply;
            io.climon_local_reply_ = 1;
            io.script_busy_active_ = true;
            io.script_busy_client_ = &script;
            append(killer, frame({"PING"}) + frame({"PING"}));
            io.script_busy_parse(&killer);
            for (auto id = killer.rob().flush_id(); id != killer.rob().dispatch_id(); ++id)
                check(killer.rob().at(id).wb_group_valid &&
                      wblat::group_end(killer.rob().at(id), id) == killer.rob().dispatch_id(), "one busy reply group");
            check(killer.rob().at(killer.rob().flush_id()).reply_skip() &&
                  !killer.rob().at(killer.rob().flush_id() + 1).reply_skip(),
                  "busy reparse restores SKIP receipt exactly once");
            bool submit = true;
            io.wb_.prepare_suppressing(killer, submit, false);
            io.wb_.pump<true>(killer);
            check(wire[killer.fd()] == eval_busy, "busy CLIENT REPLY suppression preserves response sequence");
            io.script_busy_active_ = false;
            io.script_busy_client_ = nullptr;
            return;
        }
        if (std::string(scenario) == "handoff") {
            const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
            check(fd >= 0, "serverless UNIX accept descriptor surrogate");
            Client accepted(fd);
            accepted.set_id(104);
            accepted.set_ifid_thread(worker);
            accepted.set_authenticated(true);
            io.script_busy_active_ = true;
            io.script_busy_client_ = &script;
            script.retire_queued().store(true);
            killer.retire_queued().store(true);
            io.script_busy_take_client<true>(&script);
            io.script_busy_take_client<true>(&killer);
            io.script_busy_take_client<true>(nullptr);
            check(script.retire_queued().load() && killer.retire_queued().load() &&
                  io.script_busy_client_posts_.size() == 3 && io.script_busy_pending(&script),
                  "claimed posts stay claimed and script-client notification remains untouched");
            // A real accepted handoff owns a reservation until adoption finishes.
            // Model that producer step before exercising the busy consumer.
            uint32_t inflight = 0;
            check(server.accept_inflight_cas(worker, inflight, 1), "reserve accepted handoff");
            io.script_busy_take_client<true>(&accepted);
            check(io.self_->clients().size() == 4 && accepted.recv_armed() && !accepted.closing(),
                  "new UNIX handoff is adopted without owner or ordinary retirement work");
            check(server.accept_inflight(worker) == 0, "accepted handoff releases its reservation");
            io.script_busy_active_ = false;
            io.script_busy_client_ = nullptr;
            io.collect_retire_work<true, true>();
            check(!script.retire_queued().load() && !killer.retire_queued().load() &&
                  io.script_busy_client_posts_.empty(), "ordinary consumer replays held posts exactly once");
            io.climon_untrack_client(&accepted);
            command_client_disconnected(&accepted);
            io.self_->remove_client(&accepted);
            io.self_->release_wb_slot(accepted.wb_slot());
            io.active_.erase(&accepted);
            accepted.set_in_active(false);
            ::close(fd);
            return;
        }
        if (std::string(scenario) == "transport") {
            io.script_busy_active_ = true;
            io.script_busy_client_ = &script;
            io_uring_cqe cqe{};
            cqe.res = 1;
            for (auto kind : {UrKind::Recv, UrKind::TlsRecv, UrKind::Send,
                              UrKind::TlsSend, UrKind::TlsReadPoll, UrKind::TlsWritePoll}) {
                cqe.user_data = ur_tag(kind, &killer);
                check(io.script_busy_cqe_allowed(cqe), "eligible transport completion admitted");
                cqe.user_data = ur_tag(kind, &script);
                check(!io.script_busy_cqe_allowed(cqe), "every script-client transport completion deferred");
            }
            for (auto kind : {UrKind::Wake, UrKind::DatabaseWake, UrKind::Shutdown,
                              UrKind::SnapshotStart, UrKind::SnapshotIo, UrKind::AofIo,
                              UrKind::MigrateCancel, UrKind::Close}) {
                cqe.user_data = ur_tag(kind, &killer);
                check(!io.script_busy_cqe_allowed(cqe), "control completion remains queued");
            }
            cqe.user_data = ur_tag(UrKind::Recv, &killer);
            cqe.res = -ECANCELED;
            check(!io.script_busy_cqe_allowed(cqe), "cancel completion does not run buffer cron");
            cqe.res = 0;
            check(!io.script_busy_cqe_allowed(cqe), "ordinary EOF admission deferred");
            cqe.res = 1;
            append(killer, " "); // usable receive space even with a full ROB
            for (unsigned i = 0; i != kRobWindow; ++i) {
                auto* op = killer.rob().acquire<false>();
                check(op, "full completion fixture");
                op->state.store(OpState::Issued, std::memory_order_release);
                killer.rob().publish();
            }
            for (auto kind : {UrKind::Recv, UrKind::TlsRecv, UrKind::TlsReadPoll, UrKind::TlsWritePoll}) {
                cqe.user_data = ur_tag(kind, &killer);
                check(!io.script_busy_cqe_allowed(cqe), "full ROB keeps receive and TLS-poll CQEs pinned");
            }
            killer.set_recv_armed(false);
            const auto before = receive_calls;
            io.arm_recv<true>(&killer);
            check(receive_calls == before && !killer.recv_armed(), "full ROB does not rearm or perform a receive");
            epoll_event event{};
            event.data.u64 = ur_tag(UrKind::Recv, &script);
            event.events = EPOLLIN;
            io.script_busy_defer_epoll(event);
            event.events = EPOLLOUT;
            io.script_busy_defer_epoll(event);
            check(io.script_busy_epoll_.size() == 1 &&
                  io.script_busy_epoll_[0].events == (EPOLLIN | EPOLLOUT),
                  "deferred epoll readiness coalesces without losing edges");
            check(io.script_busy_pending(&script) && !io.script_busy_pending(&killer),
                  "deferred client readiness pins connection ownership");
            io.climon_local_trackers_ = 1;
            append(helper, frame({"GET", "never-read"}));
            io.script_busy_parse(&helper);
            check(io.script_busy_can_serve(&helper),
                  "fresh BUSY read flushes while tracking is armed without enrolling a read");
            io.wb_.serve<true, false, true>(helper);
            check(wire[helper.fd()] == eval_busy, "tracking cannot hold a fresh BUSY reply");
            io.climon_local_trackers_ = 0;
            helper.append_fill("failed", 6);
            fail_send = true;
            {
                IoLoop::ScriptBusyTransportGuard failure{io, &helper};
                io.wb_.pump<true>(helper);
            }
            fail_send = false;
            check(io.script_busy_close_pending(&helper) && !io.script_busy_close_pending(&killer) &&
                  !io.wb_.take_send_failure(), "transport failure is collected for its own client");
            io.epoll_request_close(&helper);
            check(!helper.closing() && io.script_busy_close_pending(&helper) &&
                  !io.script_busy_eligible(&helper) && io.script_busy_pending(&helper),
                  "deferred close preserves first ordinary cancellation/transport teardown");
            io.script_busy_closes_.clear(); // fake unregistered descriptors are not real clients
            io.script_busy_active_ = false;
            io.script_busy_client_ = nullptr;
            return;
        }
        if (std::string(scenario) == "local") {
            io.script_busy_active_ = true;
            io.script_busy_client_ = &script;
            append(killer, frame({"HELLO", "3"}) + frame({"FUNCTION", "STATS"}) + frame({"RESET"}) + frame({"AUTH", "unused"}));
            io.script_busy_parse(&killer);
            io.script_busy_active_ = false;
            io.script_busy_client_ = nullptr;
            io.wb_.serve<true, false, true>(killer);
            check(wire[killer.fd()].starts_with("%7\r\n") &&
                  wire[killer.fd()].find("running_script") != std::string::npos &&
                  wire[killer.fd()].find("+RESET\r\n") != std::string::npos &&
                  wire[killer.fd()].find("-ERR AUTH") != std::string::npos &&
                  !killer.resp3() && server.script_busy_replies() == 0,
                  "HELLO/STATS/clean RESET/AUTH run local handlers while busy");
            check(command_local_client() == nullptr && command_local_thread() == nullptr,
                  "command TLS context restored");
            return;
        }
        if (std::string(scenario) == "quit") {
            // QUIT ends its connection from inside the handler. Its frame is consumed once: the
            // cursor stays inside the input, and a command behind it stays unread.
            const std::string quit = frame({"QUIT"});
            io.script_busy_active_ = true;
            io.script_busy_client_ = &script;
            append(killer, quit);
            append(helper, quit + frame({"PING"}));
            io.script_busy_parse(&killer);
            io.script_busy_parse(&helper);
            io.script_busy_active_ = false;
            io.script_busy_client_ = nullptr;
            check(killer.closing() && killer.rpos() == killer.rlen() &&
                  helper.closing() && helper.rpos() == quit.size() && helper.rlen() == 2 * quit.size(),
                  "QUIT while busy consumes its frame once");
            io.wb_.serve<true, false, true>(killer);
            io.wb_.serve<true, false, true>(helper);
            // The ordinary pass compacts the input of a quiescent connection next.
            killer.reset_rbuf_at_quiescence();
            helper.reset_rbuf_at_quiescence();
            check(wire[killer.fd()] == "+OK\r\n" && wire[helper.fd()] == "+OK\r\n" &&
                  killer.rlen() == 0 && helper.rlen() == quit.size() && server.script_busy_replies() == 0,
                  "QUIT is answered once and nothing behind it is");
            check(command_local_client() == nullptr && command_local_thread() == nullptr,
                  "command TLS context restored");
            return;
        }
        if (std::string(scenario) == "short") {
            append(script, frame({"EVAL", "return 7", "0"}));
            Op* op = issue(script);
            append(killer, frame({"PING"}));
            op->spec->handler(server.shard(0), *op);
            check(server.script_busy_passes() == 0 && server.script_busy_replies() == 0 &&
                  killer.rpos() == 0 && wire.empty(), "short activation never enters pass");
            return;
        }
        if (std::string(scenario) == "multi") {
            io.script_busy_active_ = true;
            io.script_busy_client_ = &script;
            append(killer, frame({"MULTI"}) + frame({"MULTI"}));
            io.script_busy_parse(&killer);
            io.script_busy_active_ = false;
            io.script_busy_client_ = nullptr;
            io.wb_.serve<true, false, true>(killer);
            append(killer, frame({"EXEC"}));
            io.parse_and_dispatch<false, 0>(&killer);
            io.wb_.serve<true, false, true>(killer);
            check(wire[killer.fd()] == "+OK\r\n-ERR MULTI calls can not be nested\r\n*0\r\n",
                  "busy transaction controls preserve queue frontier across local errors");
            wire[killer.fd()].clear();
            io.script_busy_active_ = true;
            io.script_busy_client_ = &script;
            append(killer, frame({"MULTI"}) + frame({"UNWATCH"}) + frame({"DISCARD"}));
            io.script_busy_parse(&killer);
            io.script_busy_active_ = false;
            io.script_busy_client_ = nullptr;
            io.wb_.serve<true, false, true>(killer);
            check(wire[killer.fd()] == "+OK\r\n+QUEUED\r\n+OK\r\n",
                  "busy UNWATCH inside MULTI is completely queued then discarded locally");
            wire[killer.fd()].clear();
            io.script_busy_active_ = true;
            io.script_busy_client_ = &script;
            append(killer, frame({"MULTI"}) + frame({"SET", "busyunit", "bad"}));
            io.script_busy_parse(&killer);
            check(multi_queueing(killer), "busy MULTI opens locally");
            io.script_busy_active_ = false;
            io.script_busy_client_ = nullptr;
            io.wb_.serve<true, false, true>(killer);
            append(killer, frame({"EXEC"}));
            io.parse_and_dispatch<false, 0>(&killer);
            io.wb_.serve<true, false, true>(killer);
            check(wire[killer.fd()] == std::string("+OK\r\n") + eval_busy +
                  "-EXECABORT Transaction discarded because of previous errors.\r\n",
                  "BUSY rejects queued write and dirties MULTI");
            return;
        }
        if (function) local(server, frame({"FUNCTION", "LOAD", "#!lua name=busyunit\nredis.register_function('busyunit',function() while true do end end)"}));
        std::string body = "while true do end";
        std::string key;
        if (written || shutdown) {
            for (unsigned i = 0;; ++i) {
                key = "busyunit:" + std::to_string(i);
                if (server.router().shard_of(FlatStore::hash_key(Slice(key.data(), key.size()))) == 0) break;
            }
            body = "redis.call('SET',KEYS[1],'written'); while true do end";
        }
        append(script, function ? frame({"FCALL", "busyunit", "0"})
                                : key.empty() ? frame({"EVAL", body, "0"}) : frame({"EVAL", body, "1", key}));
        Op* running = issue(script);
        running->shard = 0;
        append(script, frame({"PING"}));
        const auto own_cursor = script.rpos();
        const auto own_tail = script.rob().dispatch_id();
        if (behind || full) {
            for (unsigned i = 0; i != (full ? kRobWindow : 1); ++i) {
                Op* old = killer.rob().acquire<false>();
                check(old, "older slot");
                reply_ok(old->sink());
                old->state.store(OpState::Issued, std::memory_order_release);
                killer.rob().publish();
            }
        }
        const std::string kill = frame({function ? "FUNCTION" : "SCRIPT", "KILL"});
        if (written || shutdown) {
            append(killer, frame({"SCRIPT", "KILL"}) + frame({"SHUTDOWN", "NOSAVE"}));
        } else {
            append(killer, full ? kill : frame({"PING"}) + frame({"GET", "missing"}) + frame({"INCR", "counter"}) + kill);
            if (full) append(helper, kill);
        }
        const auto killer_cursor = killer.rpos();
        const bool inherited_failure = std::string(scenario) == "fresh";
        if (inherited_failure) {
            script.append_fill("enclosing", 9);
            fail_send = true;
            io.wb_.pump<true>(script);
            fail_send = false;
        }
        if (remote) io.self_->clients().erase(io.self_->clients().begin());
        running->spec->handler(server.shard(0), *running);
        if (remote) io.self_->clients().insert(io.self_->clients().begin(), &script);
        if (inherited_failure)
            check(io.wb_.take_send_failure() && !io.script_busy_close_pending(&killer),
                  "enclosing transport failure survives reentry without closing the killer");
        check(server.script_busy_passes() > 0, "real Lua hook ran restricted pass");
        check(script.rpos() == own_cursor && script.rob().dispatch_id() == own_tail,
              "script connection pipeline stays unread");
        check(running->reply.size() && std::string(running->reply.data(), running->reply.size()).find("Script killed") != std::string::npos,
              "endless body unwinds");
        if (written || shutdown) {
            check(wire[killer.fd()].starts_with("-UNKILLABLE "), "written script refuses KILL");
            check(server.shutting_down(), "NOSAVE stops without owner or persistence pass");
        } else {
            const std::string expected = std::string(function ? function_busy : eval_busy) +
                (function ? function_busy : eval_busy) + (function ? function_busy : eval_busy) + "+OK\r\n";
            if (behind) {
                check(wire[killer.fd()].empty(), "kill effect precedes ordered reply");
                check(server.script_kills() == 1, "behind-head kill took effect");
                killer.rob().at(killer.rob().flush_id()).state.store(OpState::Done, std::memory_order_release);
                io.wb_.serve<true, false, true>(killer);
                check(wire[killer.fd()] == "+OK\r\n" + expected, "older reply then BUSY pipeline then kill reply");
            } else if (full) {
                check(killer.rpos() == killer_cursor && killer.rob().full(), "full ROB does not read or parse");
                check(wire[killer.fd()].empty() && wire[helper.fd()] == "+OK\r\n", "fresh helper kills while full client waits");
                for (auto id = killer.rob().flush_id(); id != killer.rob().dispatch_id(); ++id)
                    killer.rob().at(id).state.store(OpState::Done, std::memory_order_release);
                io.wb_.serve<true, false, true>(killer);
                check(killer.rpos() == killer_cursor, "input retained exactly across transition");
                io.parse_and_dispatch<false, 0>(&killer);
                io.wb_.serve<true, false, true>(killer);
                std::string prefix;
                for (unsigned i = 0; i != kRobWindow; ++i) prefix += "+OK\r\n";
                check(wire[killer.fd()] == prefix + "-NOTBUSY No scripts in execution right now.\r\n" &&
                      killer.rpos() == killer.rlen() && killer.rob().quiesced(),
                      "full ROB releases old replies and handles retained KILL exactly once normally");
            } else check(wire[killer.fd()] == expected, "fresh client three exact BUSY replies then OK");
            if (!full) check(server.script_busy_replies() >= 3, "BUSY counter moves");
        }
        // The real executor publishes this only after its handler has returned.
        running->state.store(OpState::Done, std::memory_order_release);
        if (!server.shutting_down()) {
            io.wb_.serve<true, false, true>(script);
            io.parse_and_dispatch<false, 0>(&script);
            io.wb_.serve<true, false, true>(script);
            check(wire[script.fd()].ends_with("+PONG\r\n"), "script own PING runs normally after unwind");
            check(script.rob().quiesced() && script.rpos() == script.rlen(), "transition loses or duplicates no frame");
        }
    }
};
}
int main(int argc, char** argv) {
    alarm(4);
    check(argc == 4, "mode kind scenario arguments");
    check(command_registry_init(false), "registry");
    const std::string mode = argv[1];
    ScriptBusyTest fixture(mode != "2s", mode == "read-local" || mode == "combined",
                           mode == "reorder" || mode == "combined");
    fixture.run(argv[2], argv[3]);
    std::puts("PASS scriptbusy: real hook, restricted handlers, BUSY ordering and transition");
}
