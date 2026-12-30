// Run actual control paths with epollable descriptors and CQE values. No
// network listener, worker loop or process rlimit change is needed.
#include "src/core/listener.cc"
#include "src/cmd/t_server.cc"
#include <sys/wait.h>

namespace {
rlim_t ceiling;
unsigned raises;
bool fake_limit;
rlim_t hard_limit = RLIM_INFINITY;
unsigned netlink, attempts;
bool fail_barrier;
unsigned barrier_faults;
extern "C" int __wrap_accept4(int, sockaddr*, socklen_t*, int) {
    ++attempts;
    errno = ENOBUFS;
    return -1;
}
extern "C" int __real_socket(int, int, int);
extern "C" int __wrap_socket(int family, int kind, int protocol) {
    if (fake_limit && family == AF_NETLINK) {
        ++netlink;
        errno = EIO; // stop after the headroom check without opening a port
        return -1;
    }
    return __real_socket(family, kind, protocol);
}
void require(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL %s\n", what);
        std::exit(1);
    }
}
}  // namespace

extern "C" void* __real__ZnamSt11align_val_t(size_t, std::align_val_t);
extern "C" void* __wrap__ZnamSt11align_val_t(size_t bytes, std::align_val_t alignment) {
    if (fail_barrier) {
        ++barrier_faults;
        throw std::bad_alloc();
    }
    return __real__ZnamSt11align_val_t(bytes, alignment);
}

extern "C" int __real_getrlimit(__rlimit_resource_t, rlimit*);
extern "C" int __wrap_getrlimit(__rlimit_resource_t resource, rlimit* out) {
    if (!fake_limit || resource != RLIMIT_NOFILE) return __real_getrlimit(resource, out);
    *out = {ceiling, hard_limit};
    return 0;
}
extern "C" int __wrap_setrlimit(__rlimit_resource_t resource, const rlimit* limit) {
    require(fake_limit && resource == RLIMIT_NOFILE && limit->rlim_cur > ceiling, "fd raise");
    ceiling = limit->rlim_cur;
    ++raises;
    return 0;
}

namespace tomo {
struct CoreConcurrencyTest {
    static void worker(Server& server, IoLoop& loop) {
        server.cfg_.pin_threads = false;
        server.threads_.push_back(std::make_unique<ThreadCtx>());
        loop.srv_ = &server;
        loop.self_ = &server.thread(0);
        loop.self_->init(0, Role::Ifid, 1, 0);
        loop.self_->bind_io_context(&loop);
        loop.accept_generation_ = 1;
    }
    static void stale(bool epoll, bool terminal_first) {
        Server s;
        IoLoop loop;
        worker(s, loop);
        loop.epoll_ = epoll;
        std::string error;
        require(listener_reserve(s, error), "listener reservation");
        fake_limit = true;
        ceiling = s.reserved_file_descriptors();
        s.set_maxclients(0); // Force each accepted socket through a counted refusal.
        for (unsigned n : {1u, 2u}) {
            const auto old = ceiling;
            require(s.validate_maxclients(n, error) && raises == n && ceiling > old,
                    "higher maxclients funded");
            int fd[2];
            require(!socketpair(AF_UNIX, SOCK_STREAM, 0, fd), "stale socket");
            const int high = fcntl(fd[0], F_DUPFD_CLOEXEC, old);
            require(high >= int(old), "fd outside old range");
            close(fd[0]);
            const auto tag = ur_tag(UrKind::Accept, nullptr); // old generation
            io_uring_cqe success{}, terminal{};
            success.user_data = terminal.user_data = tag;
            success.res = high;
            success.flags = IORING_CQE_F_MORE;
            terminal.res = -ECANCELED;
            loop.accept_armed_ = true;
            auto deliver = [&](io_uring_cqe& cqe) {
                loop.on_accept<false, true>(&cqe, UrKind::Accept);
            };
            if (terminal_first) deliver(terminal);
            deliver(success);
            if (!terminal_first) deliver(terminal);
            // A maxclients refusal counts as rejected. Only admitted sockets increment accepts.
            require(fcntl(high, F_GETFD) == -1 && errno == EBADF &&
                        s.rejected_conns() == n && loop.self_->sig().accepts == 0,
                    "exactly one disposition above the old fd ceiling");
            close(fd[1]);
            require(loop.accept_armed_, "old terminal disarmed the current generation");
        }
        fake_limit = false;
    }

    template<class State = ListenerState>
    static void fence() {
        IoLoop loop;
        auto apply = [&](io_uring_cqe& event) {
            if constexpr (requires { State::fence_rebound_accept(loop, event); })
                State::fence_rebound_accept(loop, event);
            else
                State::fence_rebound_accept(event);
        };
        for (auto kind : kinds) {
            const auto tag = ur_tag(kind, nullptr);
            io_uring_cqe event{};
            event.user_data = tag;
            event.res = -ECANCELED;
            loop.accept_armed_ref(kind) = true;
            apply(event);
            require(event.user_data == tag && !event.flags, "failed cancel lost rearm");
            loop.accept_armed_ref(kind) = false;
            apply(event);
            const bool unix_socket = kind == UrKind::UnixAccept;
            require(ur_kind(event.user_data) == (unix_socket ? kind : UrKind::MigrateCancel),
                    "terminal disposition after cancel");
            event.user_data = tag;
            event.res = 0;
            apply(event);
            require(event.user_data == tag && event.res == 0 &&
                        bool(event.flags & IORING_CQE_F_MORE) == !unix_socket,
                    "success survives without duplicate arm");
        }
    }
    static void exhausted() {
        Server s;
        IoLoop loop;
        worker(s, loop);
        loop.epoll_ = true;
        require(loop.ep_.init(), "epoll");
        unsigned failures = 0;
        for (auto kind : kinds) {
            auto& fd = ListenerState::native(loop, kind);
            fd = eventfd(1, EFD_CLOEXEC);
            require(fd >= 0 && loop.ep_.add(fd, EPOLLIN, ur_tag(kind, nullptr)), "register");
            attempts = 0;
            require(loop.ep_.wait(0) == 1, "persistent readiness");
            loop.epoll_accept<true, true>(kind);
            if (loop.ep_.wait(0)) loop.epoll_accept<true, true>(kind);
            failures += attempts != 1;
            loop.ep_.del(fd);
        }
        require(!failures, "memory pressure retried on consecutive passes");
    }
    static void rebind(bool rollback) {
        Server s;
        IoLoop loop;
        worker(s, loop);
        loop.epoll_ = true;
        require(loop.ep_.init(), "epoll");
        auto add = [&](UrKind kind, int& fd) {
            fd = eventfd(0, EFD_CLOEXEC);
            require(fd >= 0 && loop.ep_.add(fd, EPOLLIN, ur_tag(kind, nullptr)), "registration");
            loop.backoff_accept(kind);
        };
        add(UrKind::Accept, loop.listen_fd_);
        add(UrKind::TlsAccept, loop.tls_listen_fd_);
        add(UrKind::UnixAccept, loop.unix_listen_fd_);
        const int previous = loop.listen_fd_;
        std::string error;
        require(listener_reserve(s, error), "reserve in backoff");
        auto& state = *s.listeners_;
        ListenerState::Rebind plan(s, state, 20601, s.cfg().bind_addr, -1);
        for (unsigned i = 0; i < 2; ++i) {
            plan.next[i] = eventfd(0, EFD_CLOEXEC);
            require(plan.next[i] >= 0, "replacement");
        }
        const int next = plan.next[0];
        if (rollback) plan.okay.store(false);
        ListenerState::rebind_worker(&plan, 0);
        require(loop.listen_fd_ == (rollback ? previous : next), "selected listener");
        require(loop.deferred_timers_.size() == (rollback ? 3u : 1u), "retry only surviving fds");
        uint64_t deadline = 0;
        for (auto& timer : loop.deferred_timers_) deadline = std::max(deadline, timer.deadline_ms);
        require(loop.deferred_timer_pass(deadline) == (rollback ? 3u : 1u) &&
                    loop.deferred_timers_.empty(), "one retry with no duplicate");
        for (int fd : {loop.listen_fd_, loop.tls_listen_fd_, loop.unix_listen_fd_})
            require(loop.ep_.del(fd), "all current registrations live");
    }
    static void staging(bool sufficient) {
        Server s;
        IoLoop loop;
        worker(s, loop);
        s.set_maxclients(20);
        s.cfg_.port = 0;
        s.cfg_.unixsocket = "serverless";
        s.cfg_.tls_port = 20602;
        const auto old = s.reserved_file_descriptors() + s.maxclients();
        ceiling = old;
        hard_limit = old + 1 + sufficient; // staging both TCP and TLS
        std::string error;
        fake_limit = true;
        const bool ok = cfgfix_rebind(s, 0, 20601, s.cfg_.bind_addr, error, -1);
        fake_limit = false;
        require(!ok && !cfgfix_control_busy(s) && !s.cfg_.port && s.maxclients() == 20,
                "failed preflight preserves configuration");
        require(sufficient ? (raises == 1 && ceiling == old + 2 && netlink == 1)
                           : (!netlink && !error.empty()),
                "stage both replacements before admitting a candidate");
    }
    static void plan_oom() {
        Server s;
        IoLoop loop;
        worker(s, loop);
        s.cfg_.port = 20601;
        s.cfg_.unixsocket = "serverless";
        const int original = loop.listen_fd_ = eventfd(0, EFD_CLOEXEC);
        std::string error;
        require(original >= 0 && listener_reserve(s, error), "reserve before plan failure");
        auto* const previous = s.listeners_.get();
        fake_limit = true;
        ceiling = s.reserved_file_descriptors();
        for (unsigned n : {1u, 2u}) {
            error.clear();
            require(s.validate_maxclients(n, error) && raises == n, "raise before plan failure");
            s.set_maxclients(n);
            // Disable the IP listener. The barrier is the first aligned
            // array after reservation and precedes the worker rendezvous.
            fail_barrier = true;
            const bool ok = cfgfix_rebind(s, 0, 0, s.cfg().bind_addr, error, -1);
            fail_barrier = false;
            require(!ok && barrier_faults == n && !error.empty(), "refuse failed plan");
            require(!cfgfix_control_busy(s) && s.cfg().port == 20601 && s.maxclients() == n &&
                        s.listeners_.get() == previous && previous->listeners[0].fd == original &&
                        loop.listen_fd_ == original && fcntl(original, F_GETFD) >= 0,
                    "release control and retain old descriptor and settings");
        }
        fake_limit = false;
    }
    static void bind_without_ip() {
        ListenerState state;
        std::string error;
        require(!rebind_exclusive(state, "bogus", 0, error) && !error.empty(),
                "invalid bind without IP listener");
    }
    static void reservations() {
        Server server;
        server.set_maxclients(20);
        require(server.client_reserve() && server.live_clients() == 1, "single admin");
        std::atomic<unsigned> admitted{};
        std::vector<std::thread> threads;
        std::barrier ready(20);
        for (unsigned i = 0; i < 20; ++i)
            threads.emplace_back([&] {
                ready.arrive_and_wait();
                if (server.client_reserve()) ++admitted;
            });
        for (auto& t : threads) t.join();
        require(admitted == 19 && server.live_clients() == 20, "exact admin plus 19");
        for (unsigned i = 0; i < 20; ++i) server.client_released();
        require(!server.live_clients(), "all slots returned");
    }
    static void tls(bool ca) {
        Server s;
        s.cfg_.tls_port = 20602;
        s.cfg_.tls_auth_clients = TlsAuthClients::No;
        if (ca) s.cfg_.tls_ca_cert_file = "ca.pem";
        command_bind_server(&s);
        unsigned mismatches = 0;
        for (const char* mode : {"no", "yes", "optional"}) {
            Op op;
            for (const char* arg : {"CONFIG", "SET", "tls-auth-clients", mode})
                require(op.push_arg({arg, uint32_t(std::strlen(arg))}), "tls args");
            const bool accepted = command_validate_config_set(op);
            if (accepted != (ca || !std::strcmp(mode, "no"))) ++mismatches;
        }
        require(!mismatches, "CONFIG TLS mode matches boot CA requirement");
    }
    // A change of the listeners keeps the turn of the SETs, not the table of settings. INFO reads the table and
    // goes on to the rendezvous. Another SET waits for its turn, and arrives there while it waits.
    static void turn(bool set) {
        Server server;
        IoLoop loop;
        worker(server, loop);
        server.threads_.push_back(std::make_unique<ThreadCtx>());
        server.thread(1).init(1, Role::Ifid, 2, 0);
        command_bind_server(&server);
        server.live_latency_tracking_.store(true);
        auto& coordinator = server.debug_sleep_coordinator();
        Server::DebugSleepWorker first(coordinator, 0);
        std::unique_lock hold(g_config_change_mu);
        std::atomic<bool> ready{false};
        std::thread peer([&] {
            Server::DebugSleepWorker second(coordinator, 1);
            while (!ready.load()) std::this_thread::yield();
            g_config_worker = 1;
            if (set) {
                ConfigChange mine;
                return;
            }
            Shard shard;
            Op info;
            require(info.push_arg({"INFO", 4}) && info.push_arg({"LATENCYSTATS", 12}), "info args");
            cmd_info(shard, info);
            require(info.replied(), "INFO finished");
            server.debug_sleep_poll(1);
        });
        std::atomic<unsigned> visited{};
        bool completed = coordinator.exclusive(
            0, 2, &visited, [](void* p, unsigned) { ++*static_cast<std::atomic<unsigned>*>(p); },
            [](void* p, unsigned) { static_cast<std::atomic<bool>*>(p)->store(true); }, &ready);
        hold.unlock();
        peer.join();
        require(completed && visited == 2, "the peer came to the rendezvous of CONFIG");
    }
};
}  // namespace tomo

int main(int argc, char** argv) {
    using Test = tomo::CoreConcurrencyTest;
    require(tomo::command_registry_init(false), "registry");
    struct Case { const char* name; void (*run)(); };
    const Case cases[] = {
        {"M.M34/uring", [] { Test::stale(false, false); }},
        {"M.M34/epoll", [] { Test::stale(true, true); }},
        {"M.M34/fence", Test::fence<>},
        {"M.M34/plan", Test::plan_oom},
        {"E.N07/ENOBUFS", Test::exhausted},
        {"E.N07/rebind", [] { Test::rebind(false); }},
        {"E.N07/rollback", [] { Test::rebind(true); }},
        {"L.C06/tight", [] { Test::staging(false); }},
        {"L.C06/raise", [] { Test::staging(true); }},
        {"bind", Test::bind_without_ip},
        {"B.B03", Test::reservations},
        {"L.C03/no-CA", [] { Test::tls(false); }},
        {"L.C03/CA", [] { Test::tls(true); }},
        {"O.P03/info", [] { Test::turn(false); }},
        {"O.P03/set", [] { Test::turn(true); }},
    };
    unsigned failed = 0, ran = 0;
    for (auto test : cases) {
        if (argc > 1 && std::strcmp(test.name, argv[1])) continue;
        ++ran;
        const auto child = fork();
        require(child >= 0, "fork");
        if (!child) {
            test.run();
            _exit(0);
        }
        int status;
        require(waitpid(child, &status, 0) == child, "waitpid");
        failed += status != 0;
        std::fprintf(stderr, "%s %s status=%d\n", status ? "FAIL" : "PASS", test.name, status);
    }
    return !ran || failed;
}
