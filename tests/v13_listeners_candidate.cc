// Reuse the descriptor and syscall doubles. No bind, real limit or kernel ring.
#define main original_listener_tests
#include "v13_listeners_unit.cc"
#undef main

namespace {
using namespace tomo;
unsigned failures;
void expect(bool ok, const char* label) {
    std::fprintf(stderr, "%s %s\n", ok ? "PASS" : "FAIL", label);
    failures += !ok;
}

void candidate(bool epoll) {
    Server s;
    Config cfg;
    cfg.shards = 16;
    cfg.net_io = epoll ? NetIoEngine::Epoll : NetIoEngine::Uring;
    cfg.unixsocket = "serverless";
    cfg.port = 0;
    cfg.maxclients = 20;
    require(s.prepare_boot(cfg) && s.init(cfg), "placement");
    command_bind_server(&s);
    // New steady demand exceeds the old staging peak. The hard ceiling
    // funds maxclients alone, but misses one of the new listeners by one fd.
    const unsigned next = cfg.maxclients + s.nthreads();
    const auto value = std::to_string(next);
    for (bool first : {false, true}) {
        for (bool room : {false, true}) {
            ceiling = s.reserved_file_descriptors() + cfg.maxclients;
            hard_limit = s.reserved_file_descriptors() + next + s.nthreads() - !room;
            Op op;
            for (auto arg : {"CONFIG", "SET", first ? "maxclients" : "port",
                             first ? value.c_str() : "22200", first ? "port" : "maxclients",
                             first ? "22200" : value.c_str()})
                require(op.push_arg({arg, uint32_t(strlen(arg))}), "candidate args");
            fake_limit = true;
            bool ok = command_validate_config_set(op);
            fake_limit = false;
            expect(ok == room && (!room || ceiling == hard_limit) && !s.cfg().port &&
                   s.maxclients() == cfg.maxclients, first ? "maxclients first" : "port first");
        }
    }
}

void retry() {
    Server s;
    IoLoop loop;
    CoreConcurrencyTest::worker(s, loop);
    loop.epoll_ = true;
    require(loop.ep_.init(), "epoll");
    for (auto kind : kinds) {
        auto& fd = ListenerState::native(loop, kind);
        fd = eventfd(1, EFD_CLOEXEC);
        require(fd >= 0 && loop.ep_.add(fd, EPOLLIN, ur_tag(kind, nullptr)), "registration");
        require(s.client_reserve(), "existing client");
        loop.backoff_accept(kind, 1001);
        loop.backoff_accept(kind, 2001);
        const auto deadline = loop.deferred_timers_.back().deadline_ms;
        require(loop.deferred_timers_.size() == 1 && deadline == 1000 + 1000 / s.client_hz(),
                "one retry on the original absolute cron boundary");
        require(!loop.deferred_timer_pass(deadline - 1), "no immediate retry");
        s.client_released();
        expect(loop.deferred_timer_pass(deadline - 1) == 1, "fd release before cron");
        loop.deferred_timer_pass(deadline);
        require(loop.deferred_timers_.empty() && loop.ep_.wait(0) == 1 &&
                    loop.ep_.event(0).data.u64 == loop.accept_tag(kind), "one current registration");
        if (kind != UrKind::UnixAccept) {
            // Return a descriptor to the old generation before the new arm fails.
            require(s.client_reserve(), "second client");
            loop.backoff_accept(kind, 1001);
            s.client_released();
            loop.advance_accept(kind);
            loop.backoff_accept(kind, 1001);
            require(!loop.deferred_timer_pass(deadline - 1) && !loop.ep_.wait(0),
                    "old release cannot advance a replacement");
            require(loop.deferred_timer_pass(deadline) == 1 && loop.deferred_timers_.empty() &&
                        loop.ep_.wait(0) == 1 && loop.ep_.event(0).data.u64 == loop.accept_tag(kind),
                    "only the replacement rearms at cron");
        }
        require(loop.ep_.del(fd), "remove registration");
    }
}

void fallback() {
    for (auto kind : kinds) {
        Server s;
        IoLoop loop;
        CoreConcurrencyTest::worker(s, loop);
        int fd = ListenerState::native(loop, kind) = eventfd(1, EFD_CLOEXEC);
        require(fd >= 0, "fd");
        unsigned head = 0;
        io_uring_sqe entries[4]{};
        auto& q = loop.ring_.raw()->sq;
        q.khead = &head;
        q.sqes = entries;
        q.ring_entries = std::size(entries);
        q.ring_mask = q.ring_entries - 1;
        loop.arm_accept(kind);
        require(q.sqe_tail == 1 && entries[0].ioprio & IORING_ACCEPT_MULTISHOT, "multishot");
        io_uring_cqe terminal{};
        terminal.user_data = entries[0].user_data;
        terminal.res = -EOPNOTSUPP;
        loop.on_accept<false, true>(&terminal, kind);
        expect(q.sqe_tail == 2 && entries[1].opcode == IORING_OP_ACCEPT &&
               !(entries[1].ioprio & IORING_ACCEPT_MULTISHOT), "unsupported multishot falls back");
        terminal.user_data = entries[1].user_data;
        terminal.res = -ENOMEM;
        loop.on_accept<false, true>(&terminal, kind);
        expect(q.sqe_tail == 2 && !loop.accept_armed_ref(kind) &&
               loop.deferred_timers_.size() == 1, "uring pressure waits");
        if (loop.deferred_timers_.empty()) continue;
        const auto deadline = loop.deferred_timers_.back().deadline_ms;
        require(loop.deferred_timer_pass(deadline) == 1 && q.sqe_tail == 3 &&
                !(entries[2].ioprio & IORING_ACCEPT_MULTISHOT), "one cron rearm, still single");
    }
}
}
int main() {
    require(tomo::command_registry_init(false), "registry");
    candidate(false);
    candidate(true);
    retry();
    fallback();
    return failures != 0;
}
