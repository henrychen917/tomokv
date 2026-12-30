// Deterministic busy-service CQ schedules; no sockets, kernel ring or worker threads.
// Build: make BUILD_ROOT=build/busyrecv build/busyrecv/busyrecv-unit
// The syscall boundary is mocked; completion filtering, provided buffers, FIFO, RESP,
// ROB, handlers and receive arming are production code. Renaming just the two cold
// entry points ensures a PRE-header control cannot select POST's linked template.
#define script_busy_connections busyrecv_test_connections
#define script_busy_cqe_allowed busyrecv_test_cqe_allowed
#ifdef BUSYRECV_CONTROL_HEADER
#include BUSYRECV_CONTROL_HEADER
#else
#include "src/core/io_loop.h"
#endif
#include <string>

using namespace tomo;

extern "C" int __wrap_io_uring_submit_and_get_events(io_uring*) noexcept { return 0; }
extern "C" int __wrap_io_uring_submit(io_uring*) noexcept { return 0; }
extern "C" int __wrap_io_uring_register_buf_ring(io_uring*, io_uring_buf_reg*, unsigned) noexcept {
    return 0;
}

static void check(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL busyrecv: %s\n", message);
        std::exit(1);
    }
}

static std::string frame(std::initializer_list<std::string> args) {
    std::string out = "*" + std::to_string(args.size()) + "\r\n";
    for (const auto& arg : args)
        out += "$" + std::to_string(arg.size()) + "\r\n" + arg + "\r\n";
    return out;
}

namespace tomo {
struct ScriptBusyTest {
    Server server;
    IoLoop io;
    Client script{101}, killer{102}, closing{103};
    RecvMultishotCounters stats;
    unsigned cq_head = 0, cq_tail = 0, sq_head = 0, mask = 63, entries = 64;
    io_uring_cqe cqes[64]{};
    io_uring_sqe sqes[64]{};
    uint32_t worker;
    uint64_t generation;
    Op* carrier;

    ScriptBusyTest() {
        Config cfg;
        cfg.shards = 16;
        cfg.databases = kSingleDatabase ? 1 : 16;

        cfg.key_lb = cfg.client_lb = 0;
        cfg.save.clear();
        cfg.net_io = NetIoEngine::Epoll;
        cfg.thread_mode = ThreadMode::Fused;
        check(server.prepare_boot(cfg) && server.init(cfg), "serverless setup");
        command_bind_server(&server);
        std::string error;
        check(acl_initialize(server, cfg, error), "ACL setup");
        worker = server.placement().ifid_threads().front();
        io.srv_ = &server;
        io.self_ = &server.thread(worker);
        for (Client* c : {&script, &killer, &closing}) {
            c->set_id(c->fd());
            c->set_ifid_thread(worker);
            c->set_authenticated(true);
            c->set_recv_armed(true);
            io.self_->add_client(c);
            c->set_wb_slot(io.self_->assign_wb_slot(c));
        }
        closing.mark_closing();
        io.wb_.bind(&io.ring_, nullptr, [](void*, int32_t, const char*) { check(false, "no borrow"); },
                    nullptr, [](void*, Client&, Op&) { check(false, "no retire callback"); },
                    server.client_obuf_armed_ptr(), nullptr, [](void*, Client&) { return false; },
                    &io.cached_now_s_, &io.self_->sig());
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
        ring->sq.kring_mask = &mask;
        ring->sq.kring_entries = &entries;
        ring->sq.ring_mask = mask;
        ring->sq.ring_entries = entries;
        ring->sq.sqes = sqes;
        io.msr_on_ = true;
        io.msr_stats_ = &stats;
        check(io.msr_ring_.setup(ring, 8, kRbufInitial) == 0, "provided-buffer setup");
        killer.msr_set(Client::kMsrEligible | Client::kMsrArmed);
        script.msr_set(Client::kMsrEligible | Client::kMsrArmed);
        closing.msr_set(Client::kMsrEligible | Client::kMsrArmed);
        const auto input = frame({"EVAL", "while true do end", "0"});
        size_t available = 0;
        char* dst = script.read_space(input.size(), available, true);
        check(dst && available >= input.size(), "script capacity");
        std::memcpy(dst, input.data(), input.size());
        script.commit_read(input.size());
        carrier = script.rob().acquire<false>(script.op_route_flags());
        uint32_t pos = 0;
        check(resp_parse_limited(script.rbuf(), script.rlen(), pos, *carrier, nullptr,
                                 1024 * 1024, 512ull * 1024 * 1024) == ParseResult::Ok, "script RESP");
        carrier->spec = command_lookup(carrier->cmd_name());
        check(carrier->spec, "script command registered");
        script.advance_parse(pos);
        carrier->state.store(OpState::Issued);
        script.rob().publish();
        server.set_script_time_limit(1);
        generation = (now_ns() - 2000000) & ~uint64_t(15);
        server.script_publish(worker, generation, false);
    }

    ~ScriptBusyTest() {
        server.script_unpublish(worker);
        for (Client* c : {&script, &killer, &closing}) {
            for (auto id = c->rob().flush_id(); id != c->rob().dispatch_id(); ++id)
                c->rob().at(id).state.store(OpState::Done);
            c->rob().drain([](Op&) {});
            c->set_recv_armed(false);
            c->set_send_inflight(false);
        }
        io.self_->clients().clear();
        *io.ring_.raw() = {};
    }

    void completion(Client& c, int res, uint32_t flags = 0) {
        auto& cqe = cqes[cq_tail++];
        cqe.user_data = ur_tag(UrKind::RecvMulti, &c);
        cqe.res = res;
        cqe.flags = flags;
    }

    void data(uint16_t bid, const std::string& bytes, bool more) {
        std::memcpy(io.msr_ring_.data(bid), bytes.data(), bytes.size());
        completion(killer, bytes.size(), IORING_CQE_F_BUFFER |
                   (uint32_t(bid) << IORING_CQE_BUFFER_SHIFT) | (more ? IORING_CQE_F_MORE : 0));
    }

    void park(uint16_t bid, const std::string& bytes) {
        std::memcpy(io.msr_ring_.data(bid), bytes.data(), bytes.size());
        io.msr_ring_.take(bid);
        io.msr_park(&killer, bid, 0, bytes.size());
        io.msr_release(&killer, bid);
        check(io.msr_ring_.pinned() == 1, "parked buffer remains pinned");
    }

    void pass() { io.script_busy_connections<false>(carrier, false, generation); }

    void run(const std::string& scenario) {
        const auto kill = frame({"SCRIPT", "KILL"});
        const bool eof = scenario == "eof" || scenario == "parked-eof";
        const bool full = scenario == "full";
        const bool parse = scenario == "data" || scenario == "parked-data" ||
                           scenario == "parked-eof" || full;
        if (scenario != "enobufs" && !eof && scenario != "unsupported")
            killer.msr_set(Client::kMsrSingle | Client::kMsrCancel);
        if (full) {
            for (unsigned n = 0; n != kRobWindow; ++n) {
                Op* op = killer.rob().acquire<false>(killer.op_route_flags());
                check(op, "fill ROB");
                op->state.store(OpState::Issued);
                killer.rob().publish();
            }
            data(0, kill, true);
            completion(killer, -ECANCELED);
        } else if (scenario == "parked-data") {
            park(0, kill.substr(0, 9));
            data(1, kill.substr(9), false);
        } else if (scenario == "data") {
            data(0, kill, false);
        } else {
            if (scenario == "parked-eof") park(0, kill);
            completion(killer, eof ? 0 : scenario == "enobufs" ? -ENOBUFS :
                       scenario == "error" ? -ECONNRESET : scenario == "unsupported" ? -EINVAL :
                       -ECANCELED);
        }
        // Neither the script caller, a closing client nor unrelated control CQEs may be consumed.
        completion(script, -ECANCELED);
        completion(closing, -ECANCELED);
        cqes[cq_tail++].user_data = ur_tag(UrKind::AofIo, nullptr);
        pass();
        if (full) {
            check(stats.ends == 0 && stats.completions == 0 && killer.recv_armed() &&
                  killer.msr_armed() && !server.script_requested(worker),
                  "full ROB defers both data and terminal in order");
            for (auto id = killer.rob().flush_id(); id != killer.rob().dispatch_id(); ++id)
                killer.rob().at(id).state.store(OpState::Done);
            killer.rob().drain([](Op&) {});
            pass();
        }
        check(stats.ends == 1, "busy pass consumed the original multishot terminal");
        check(!(killer.msr_flags() & Client::kMsrCancel), "original terminal clears cancel state");
        check(stats.enobufs == (scenario == "enobufs" ? 1 : 0), "ENOBUFS accounted exactly once");
        check(!killer.msr_held() && io.msr_ring_.pinned() == 0, "parked bytes delivered before rearm");
        unsigned receives = 0, sends = 0;
        const io_uring_sqe* bridge = nullptr;
        for (unsigned i = 0; i != io.ring_.raw()->sq.sqe_tail; ++i) {
            const auto& sqe = sqes[i];
            if (sqe.opcode == IORING_OP_RECV) {
                ++receives;
                check(ur_ptr<Client>(sqe.user_data) == &killer, "receive belongs to killer");
                check(!(sqe.ioprio & IORING_RECV_MULTISHOT) &&
                      ur_kind(sqe.user_data) == UrKind::Recv,
                      "busy pass chooses a single-shot receive");
                if (scenario == "enobufs") bridge = &sqe;
            }
            sends += sqe.opcode == IORING_OP_SEND;
        }
        check(receives == (eof || scenario == "error" ? 0u : 1u), "next receive armed in busy pass");
        if (eof) {
            check(!killer.msr_armed() && killer.recv_armed() && io.script_busy_ends_.size() == 1,
                  "EOF replaces kernel fence with deferred admission fence");
        } else if (scenario == "error") {
            check(!killer.recv_armed() && io.script_busy_close_pending(&killer), "error defers close");
        } else {
            check(killer.recv_armed(), "new request keeps lifetime fence");
        }
        pass();  // parked EOF bytes parse here; no terminal may be consumed twice
        check(stats.ends == 1, "terminal consumed exactly once across passes");
        check(stats.bytes == (parse ? kill.size() : 0), "each received byte committed exactly once");
        if (parse) {
            check(server.script_requested(worker), "racing/parked KILL bytes parsed in order");
            unsigned replies = 0;
            for (unsigned i = 0; i != io.ring_.raw()->sq.sqe_tail; ++i) {
                const auto& sqe = sqes[i];
                if (sqe.opcode != IORING_OP_SEND) continue;
                check(std::string(reinterpret_cast<const char*>(sqe.addr), sqe.len) == "+OK\r\n",
                      "exactly one KILL reply, with no duplicated bytes");
                ++replies;
            }
            check(replies == 1, "one KILL reply submitted");
        } else check(sends == 0 && !server.script_requested(worker), "no invented command bytes");
        if (scenario == "enobufs") {
            check(bridge && bridge->addr && bridge->len && killer.msr_single() &&
                  killer.msr_streak() == kRecvBridgeArmed && !killer.msr_armed(),
                  "ENOBUFS arms exactly one single-shot bridge");
            const unsigned next = io.ring_.raw()->sq.sqe_tail;
            *reinterpret_cast<char*>(bridge->addr) = '*';  // incomplete RESP frame
            auto& cqe = cqes[cq_tail++];
            cqe.user_data = bridge->user_data;
            cqe.res = 1;
            cqe.flags = 0;
            pass();
            check(io.ring_.raw()->sq.sqe_tail == next + 1 &&
                  sqes[next].opcode == IORING_OP_RECV &&
                  (sqes[next].ioprio & IORING_RECV_MULTISHOT) &&
                  sqes[next].user_data == ur_tag(UrKind::RecvMulti, &killer) &&
                  killer.recv_armed() && killer.msr_armed() && !killer.msr_single() &&
                  !killer.msr_streak() && killer.rlen() - killer.rpos() == 1 &&
                  !server.script_requested(worker) && stats.ends == 1 && stats.enobufs == 1,
                  "bridge byte commits once and restores multishot");
        }
        unsigned deferred = 0;
        io.ring_.for_each_cqe([&](io_uring_cqe* cqe) {
            check(cqe->user_data == ur_tag(UrKind::RecvMulti, &script) ||
                  cqe->user_data == ur_tag(UrKind::RecvMulti, &closing) ||
                  cqe->user_data == ur_tag(UrKind::AofIo, nullptr), "only excluded CQEs remain");
            ++deferred;
        });
        check(deferred == 3 && script.recv_armed() && script.msr_armed() && closing.recv_armed(),
              "origin/control/closing CQEs preserved exactly once with fences intact");
        std::printf("PASS busyrecv: %s\n", scenario.c_str());
    }
};
template void IoLoop::script_busy_connections<false>(Op*, bool, uint64_t);
}  // namespace tomo

int main(int argc, char** argv) {
    check(command_registry_init(false), "command registry");
    if (argc == 2) {
        ScriptBusyTest test;
        test.run(argv[1]);
    } else {
        for (const char* scenario : {"cancel", "enobufs", "eof", "data", "parked-data",
                                      "parked-eof", "full", "error", "unsupported"}) {
            ScriptBusyTest test;
            test.run(scenario);
        }
    }
    return 0;
}
