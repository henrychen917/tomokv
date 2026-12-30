// Required audit. Drive CONFIG on a single parked issuer, either side of the actual 5 s
// deadline. No listening sockets. Real writes, a real ring, synthetic cancel and accept outcomes.
#include "src/core/listener.cc"
#include <filesystem>

namespace {
void require(bool ok, const char* why) {
    if (!ok) {
        std::fprintf(stderr, "FAIL %s\n", why);
        std::exit(1);
    }
}
uint64_t clock_ns;
constexpr uint64_t second = 1000000000;
unsigned cancels;
bool partial;
}
extern "C" int __real_clock_gettime(clockid_t, timespec*);
extern "C" int __wrap_clock_gettime(clockid_t id, timespec* t) {
    if (clock_ns && id == CLOCK_MONOTONIC) {
        t->tv_sec = clock_ns / second;
        t->tv_nsec = clock_ns % second;
        return 0;
    }
    return __real_clock_gettime(id, t);
}
extern "C" int __wrap_io_uring_register_sync_cancel(io_uring*, io_uring_sync_cancel_reg* cancel) {
    require(cancel->timeout.tv_sec == 5 && (cancel->flags & IORING_ASYNC_CANCEL_FD), "issuer cancel");
    ++cancels;
    return partial && cancels == 2 ? -ETIME : 0;
}

namespace tomo {
struct PersistFixTest {
    static void deny_fd(AofManager& log) {
        const int fd = open(log.file_path_.c_str(), O_RDONLY);
        require(fd >= 0 && dup2(fd, log.fd_) == log.fd_, "read-only increment");
        close(fd);
    }
};
struct CoreConcurrencyTest {
    Server s;
    IoLoop loop;
    ListenerState listeners;
    char directory[sizeof("build/drain-XXXXXX")] = "build/drain-XXXXXX";
    unsigned passes = 0;
    bool late = false;
    bool unbound = false;
    CoreConcurrencyTest() {
        Config cfg;
        require(mkdtemp(directory), "directory");
        cfg.dir = directory;
        cfg.shards = 16;
        cfg.appendonly = true;
        cfg.appendfsync = AppendFsyncPolicy::No;
        cfg.net_io = NetIoEngine::Epoll;  // normal write, independent of accept cancellation
        cfg.thread_mode = ThreadMode::Fused;
        require(s.prepare_boot(cfg) && s.init(cfg) && s.nthreads() == 1, "single parked owner");
        loop.srv_ = &s;
        loop.self_ = &s.thread(0);
        loop.self_->bind_io_context(&loop);
        loop.aof_bound_ = true;
        loop.epoll_ = false;
        g_ring_epoll_mode = false;
        require(loop.ring_.init(64), "ring");
        loop.self_->set_ring(&loop.ring_);
        std::string error;
        require(s.aof().bind_writer(*loop.self_, loop.ring_, error), "writer");
        cfgfix_register_executor(&s, 0, this, [](void* p, int action) {
            auto& f = *static_cast<CoreConcurrencyTest*>(p);
            if (action == 0) {
                f.unbound = true;
                return true;
            }
            require(action == 2 && ++f.passes <= 2, "disable drain");
            if (f.passes == 1) {
                AofOwnerContext ctx{0, &f.loop.ring_, &f.loop.self_->sig()};
                auto& producer = f.s.shard(0).store().aof();
                require(producer.record_delete(Slice("key", 3)) && producer.flush(ctx) &&
                        f.s.aof().pending_chunks(), "real posted frame");
                return false;
            }
            clock_ns += f.late ? 5 * second + 1 : 5 * second - 1;
            return true;
        });
    }
    ~CoreConcurrencyTest() {
        clock_ns = 0;
        loop.self_->set_ring(nullptr);
        std::filesystem::remove_all(directory);
    }
    void run(bool after, bool failure, bool cancel) {
        late = after;
        partial = cancel;
        cancels = 0;
        const bool refuse = late || failure || partial;
        if (failure) PersistFixTest::deny_fd(s.aof());
        const uint16_t port = s.cfg().port;
        ListenerState::Rebind plan(s, listeners, refuse ? 0 : port, s.cfg().bind_addr, 0);
        int pair[2]{};
        if (refuse) {
            require(plan.listeners && !socketpair(AF_UNIX, SOCK_STREAM, 0, pair), "old sockets");
            s.set_maxclients(0);
            for (unsigned i : {0u, 1u}) {
                auto& listener = listeners.listeners[i];
                listener.kind = kinds[i];
                listener.fd = ListenerState::native(loop, kinds[i]) = eventfd(0, EFD_CLOEXEC);
                require(listener.fd >= 0, "old binding");
                loop.accept_armed_ref(kinds[i]) = true;
            }
            // Put a stale success on the actual issuer's CQ. The barrier must leave the socket
            // for on_accept but prevent the ordinary loop from arming it a second time.
            auto* sqe = loop.ring_.sqe();
            require(sqe, "stale SQE");
            io_uring_prep_nop(sqe);
            sqe->user_data = ur_tag(UrKind::Accept, nullptr);
            io_uring_cqe* event;
            loop.ring_.submit();
            require(!io_uring_wait_cqe(loop.ring_.raw(), &event), "stale CQE");
            event->res = pair[0];
        }
        clock_ns = second;
        ListenerState::rebind_worker(&plan, 0);
        clock_ns = 0;
        require(plan.okay == !refuse && s.cfg().appendonly == refuse &&
                s.aof().configured() == refuse && loop.aof_bound_ == refuse && unbound != refuse,
                "all bindings follow the decision");
        require(passes == (partial ? 0u : 2u), "drain interleaving");
        if (refuse) {
            require(cancels == 2 && loop.accept_armed_ && loop.tls_accept_armed_ &&
                    !loop.accept_quiescing_ && s.cfg().port == port &&
                    loop.listen_fd_ == listeners.listeners[0].fd &&
                    loop.tls_listen_fd_ == listeners.listeners[1].fd, "re-arm old descriptors");
            require(partial || (plan.error == "AOF producers could not drain" &&
                    s.aof().failed() == failure && s.aof().records_written() == unsigned(!failure)),
                    "deadline cannot certify persistence");
            // A persistence pump can already have deferred this CQE off the kernel ring.
            unsigned delivered = 0;
            loop.ring_.for_each_cqe([&](io_uring_cqe* event) {
                if (event->res != pair[0]) return;
                require(event->flags & IORING_CQE_F_MORE, "success retained without rearm");
                ++delivered;
                loop.on_accept<false, true>(event, UrKind::Accept);
            });
            require(delivered == 1, "one stale socket");
            require(loop.accept_armed_ && s.rejected_conns() == 1 &&
                    fcntl(pair[0], F_GETFD) < 0 && errno == EBADF, "exactly one disposition");
            close(pair[1]);
            close(loop.listen_fd_);
            close(loop.tls_listen_fd_);
        }
        std::printf("PASS disable late=%d failure=%d partial=%d\n", late, failure, partial);
    }
};
}
int main() {
    alarm(30);
    cpu_set_t allowed, one;
    CPU_ZERO(&one);
    require(!sched_getaffinity(0, sizeof(allowed), &allowed), "affinity");
    for (unsigned i = 0; i < CPU_SETSIZE; ++i) {
        if (!CPU_ISSET(i, &allowed)) continue;
        CPU_SET(i, &one);
        break;
    }
    require(!sched_setaffinity(0, sizeof(one), &one), "issuer affinity");
    require(tomo::command_registry_init(false, true), "commands");
    for (bool late : {false, true}) for (bool failed : {false, true})
        std::make_unique<tomo::CoreConcurrencyTest>()->run(late, failed, false);
    std::make_unique<tomo::CoreConcurrencyTest>()->run(false, false, true);
}
