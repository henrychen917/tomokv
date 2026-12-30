// No listeners. A local socket becomes readable after the initial empty drain,
// while this same physical thread is servicing its owner. The first look on
// return must find it, with no rescue enter, second packet or timer.
#include "src/net/uring.h"
#include "src/core/genthread_pipeline.h"
#include "src/net/epoll.h"
#include <sys/socket.h>
#include <cassert>
#include <cstdio>

using namespace tomo;
enum class Mode { Native, Unsupported, Reduce, Exhaust, Epoll };
static Mode mode;
static unsigned attempts;

extern "C" int __real_io_uring_queue_init_params(unsigned, io_uring*, io_uring_params*);
extern "C" int __wrap_io_uring_queue_init_params(unsigned n, io_uring* r, io_uring_params* p) {
    ++attempts;
    if (mode == Mode::Exhaust || (mode == Mode::Reduce && n > 512)) return -ENOMEM;
    if (mode == Mode::Unsupported && (p->flags & IORING_SETUP_TASKRUN_FLAG)) return -EINVAL;
    return __real_io_uring_queue_init_params(n, r, p);
}

namespace {
struct Pair {
    int fd[2];
    Pair() { assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fd) == 0); }
    ~Pair() { for (int f : fd) assert(close(f) == 0); }
    void publish() { assert(write(fd[1], "x", 1) == 1); }
    void consume() {
        char c;
        assert(read(fd[0], &c, 1) == 1 && c == 'x');
        assert(read(fd[0], &c, 1) == -1 && errno == EAGAIN);
    }
};

// Publish only from a real callback, after an empty IO observation. Refuse
// to score a missing callback or a second chance to poll the socket.
void during_service(Ring& service, Pair& socket) {
    const auto tag = ur_tag(UrKind::Wake, nullptr);
    if (service.wake_fd() >= 0) {
        assert(service.msg_to(service, tag));
        service.drain_wake_fd();
    } else {
        auto* s = service.sqe();
        assert(s);
        io_uring_prep_nop(s);
        s->user_data = tag;
        assert(service.submit_and_reap() == 1);
    }
    assert(service.for_each_cqe([&](io_uring_cqe* c) {
        assert(c->user_data == tag && c->res == 0);
        socket.publish();
    }) == 1);
}

bool native(Ring& r, Ring& peer, bool owner) {
    Pair socket;
    auto* raw = r.raw();
    auto* s = r.sqe();
    assert(s);
    io_uring_prep_poll_add(s, socket.fd[0], POLLIN);
    s->user_data = ur_tag(UrKind::DatabaseWake, nullptr);
    assert(r.submit_and_reap() == 1);
    assert(!r.buffered_completion_ready() && !r.completion_service_needed());
    during_service(peer, socket);
    const bool cut = r.long_yield_completion_ready();
    const bool before_park = r.buffered_completion_ready();
    const bool signaled = *raw->sq.kflags & IORING_SQ_TASKRUN;
    const unsigned cq = io_uring_cq_ready(raw);
    // Drain even on a failing PRE. A positive witness after this point cannot
    // turn the pre-enter result green.
    assert(r.submit_and_reap() >= 0);
    unsigned seen = r.for_each_cqe([](io_uring_cqe* c) {
        assert(ur_kind(c->user_data) == UrKind::DatabaseWake && (c->res & POLLIN));
    });
    assert(seen == 1 && !r.buffered_completion_ready());
    socket.consume();
    bool supported = mode != Mode::Unsupported;
    bool ok = cut && before_park && (signaled || cq == 1) &&
              (r.deferred() == supported) && bool(raw->flags & IORING_SETUP_TASKRUN_FLAG) == supported;
    std::printf("%s %s sq=%u cq=%u effective=%x signal=%d visible=%u cut=%d park=%d drained=%u\n",
                ok ? "PASS" : "FAIL", owner ? "EX" : "IO", raw->sq.ring_entries,
                raw->cq.ring_entries, raw->flags, signaled, cq, cut, before_park, seen);
    return ok;
}

void epoll(Ring& io, Ring& owner) {
    Pair socket;
    EpollSet ep;
    assert(ep.init());
    assert(io.wake_fd() >= 0 && owner.wake_fd() >= 0 && io.wake_fd() != owner.wake_fd());
    assert(ep.add(socket.fd[0], EPOLLIN | EPOLLET, ur_tag(UrKind::Recv, nullptr)));
    assert(ep.add(io.wake_fd(), EPOLLIN, ur_tag(UrKind::Wake, nullptr)));
    assert(ep.wait(0) == 0);
    during_service(owner, socket);
    assert(ep.wait(0) == 1 && ur_kind(ep.event(0).data.u64) == UrKind::Recv);
    socket.consume();
    assert(ep.wait(0) == 0);
    assert(owner.msg_to(io, ur_tag(UrKind::DatabaseWake, nullptr)));
    assert(ep.wait(0) == 1 && ur_kind(ep.event(0).data.u64) == UrKind::Wake);
    io.drain_wake_fd();
    assert(io.for_each_cqe([](io_uring_cqe* c) { assert(ur_kind(c->user_data) == UrKind::DatabaseWake); }) == 1);
    assert(ep.wait(0) == 0);
    // Force B1 to spill past the inline array and harvest every edge in one wait.
    std::vector<int> fds(EpollSet::kMaxEvents + 1);
    for (int& fd : fds) {
        fd = eventfd(1, EFD_NONBLOCK | EFD_CLOEXEC);
        assert(fd >= 0 && ep.add(fd, EPOLLIN | EPOLLET, fd));
    }
    std::vector<bool> seen(fds.size());
    {
        const int count = static_cast<int>(fds.size());
        assert(ep.wait(0) == count);
        for (int i = 0; i < count; ++i) {
            int fd = ep.event(i).data.u64;
            auto pos = std::find(fds.begin(), fds.end(), fd) - fds.begin();
            assert(size_t(pos) < seen.size() && !seen[pos]);
            seen[pos] = true;
        }
    }
    assert(ep.wait(0) == 0);
    for (int fd : fds) assert(close(fd) == 0);
    std::printf("PASS epoll socket, mailbox and %zu distinct edges\n", fds.size());
}
}

int main() {
    unsigned errors = 0;
    for (Mode m : {Mode::Native, Mode::Unsupported, Mode::Reduce, Mode::Exhaust, Mode::Epoll}) {
        mode = m;
        attempts = 0;
        unsigned failed = ~0u;
        const char* issuer = nullptr;
        g_ring_epoll_mode = m == Mode::Epoll || !ring_reserve_boot(1, failed, issuer);
        assert(g_ring_epoll_mode == (m == Mode::Exhaust || m == Mode::Epoll));
        if (m == Mode::Exhaust) assert(!failed && issuer && g_ring_boot_errno == ENOMEM);
        if (m == Mode::Epoll) assert(!attempts);
        unsigned before = attempts;
        Ring owner, io;
        owner.bind_entry_counters(0, true);
        owner.track_owned_completions();
        io.bind_entry_counters(0, false);
        assert(owner.init(owner_ring_entries(1)) && io.init(worker_ring_entries(1, UINT32_MAX)));
        assert(attempts == before && g_boot_rings.rings.empty());
        if (g_ring_epoll_mode) epoll(io, owner);
        else {
            errors += !native(owner, io, true);
            errors += !native(io, owner, false);
        }
    }
    return errors != 0;
}
