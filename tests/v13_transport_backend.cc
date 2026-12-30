// Fault the actual issuer APIs. The simulated kernel advances khead before returning,
// including on a partial submission. Run each terminal fault in its own process.
#include "src/net/epoll.h"
#include "src/net/uring.h"
#include <array>
#include <cassert>
#include <string_view>
#include <sys/socket.h>
using namespace tomo;

namespace {
std::string_view scenario;
unsigned calls, waits;
io_uring_sqe sq[4]{};
io_uring_cqe cq[4]{};
unsigned accepted = UINT_MAX - 1, head, tail;
std::array<int, 3> pins{1, 1, 1};

void bind(Ring& issuer) {
    auto* r = issuer.raw();
    r->sq.khead = &accepted;
    r->sq.sqe_head = r->sq.sqe_tail = accepted;
    r->sq.ring_entries = std::size(sq);
    r->sq.ring_mask = std::size(sq) - 1;
    r->sq.sqes = sq;
    r->cq.khead = &head;
    r->cq.ktail = &tail;
    r->cq.ring_entries = std::size(cq);
    r->cq.ring_mask = std::size(cq) - 1;
    r->cq.cqes = cq;
}

int enter(io_uring* r) {
    assert(++calls < 8);
    if (scenario == "hard-enter") return -EIO;
    if (scenario == "idle-enter") return -EBADF;
    if (scenario == "expired") return -ETIME;
    auto& q = r->sq;
    q.sqe_head = q.sqe_tail;  // liburing flushed its private tail
    if (calls == 2) {
        if (scenario == "pressure") return -EBUSY;
        if (scenario == "again") return -EAGAIN;
        if (scenario == "empty") return 0;
        if (scenario == "nomem") return -ENOMEM;
        return -EINTR;
    }
    if (calls == 3 && scenario == "signals") return -EINTR;
    unsigned count = 0;
    while (accepted != q.sqe_tail) {
        auto& entry = sq[accepted++ & q.ring_mask];
        auto& e = cq[tail++ & r->cq.ring_mask];
        e.user_data = entry.user_data;
        switch (entry.opcode) {
            case IORING_OP_SEND:
            case IORING_OP_RECV:
                assert(entry.addr == reinterpret_cast<uintptr_t>(ur_ptr<int>(e.user_data)));
                e.res = entry.len;
                break;
            case IORING_OP_MSG_RING:
                ur_ptr<Ring>(e.user_data)->interrupt();
                break;
            default: assert(entry.opcode == IORING_OP_NOP && ur_kind(e.user_data) == UrKind::WakeSent);
        }
        ++count;
        if (calls == 1) break;
    }
    return count;
}

void batch(Ring& issuer) {
    g_ring_epoll_mode = true;
    Ring peer;
    assert(peer.init(1));
    g_ring_epoll_mode = false;
    issuer.track_owned_completions();
    for (unsigned i = 0; i != pins.size(); ++i) {
        auto* s = issuer.sqe();
        assert(s);
        if (i == 1) {
            io_uring_prep_recv(s, -1, &pins[i], sizeof(int), 0);
            s->user_data = ur_tag(UrKind::Recv, &pins[i]);
        } else {
            io_uring_prep_send(s, -1, &pins[i], sizeof(int), 0);
            s->user_data = ur_tag(UrKind::Send, &pins[i]);
        }
    }
    // A wake in the unaccepted suffix may go out-of-band. Its source CQE is
    // still owed exactly once and may never retire a socket operation.
    auto* s = issuer.sqe();
    assert(s);
    io_uring_prep_msg_ring(s, -1, 0, ur_tag(UrKind::Wake, nullptr), 0);
    s->user_data = ur_tag(UrKind::WakeSent, &peer);
    issuer.note_owned_completion();
    if (scenario == "submit") issuer.submit();
    else if (scenario == "park") issuer.submit_and_wait_ns(1, 1000);
    else issuer.submit_and_reap();

    const unsigned interruptions = scenario == "signals" ? 2 : 1;
    if (scenario == "pressure" || scenario == "again" || scenario == "empty" ||
        scenario == "nomem" || scenario == "signals") {
        assert(issuer.sq_ready() == 3 && calls == 1 + interruptions && tail == 1);
        assert(issuer.for_each_cqe([](io_uring_cqe* e) {
            assert(ur_ptr<int>(e->user_data) == &pins[0]);
            --pins[0];
        }) == 1);
        issuer.submit_and_reap();
    }
    assert(!issuer.sq_ready() && calls == 2 + interruptions && waits == unsigned(scenario == "park"));
    unsigned wakes = 0;
    issuer.for_each_cqe([&](io_uring_cqe* e) {
        if (ur_kind(e->user_data) == UrKind::Wake) ++wakes;
        else {
            auto* id = ur_ptr<int>(e->user_data);
            assert(e->res == sizeof(int) && *id == 1);
            assert(ur_kind(e->user_data) == (id == &pins[1] ? UrKind::Recv : UrKind::Send));
            --*id;
        }
    });
    assert(head == 4 && wakes == 1 && issuer.owned_completions() == 0);
    assert(peer.for_each_cqe([](io_uring_cqe* e) {
        assert(e->user_data == ur_tag(UrKind::Wake, nullptr));
    }) == 1);
    for (int pin : pins) assert(pin == 0);
}

// Real ring with an accepted receive and an unsubmitted send. On a dead
// issuer the parent must see EOF without the held send ever reaching it.
void native(Ring& issuer, int fd) {
    assert(issuer.init(4));
    char byte = 0;
    auto* s = issuer.sqe();
    io_uring_prep_recv(s, fd, &byte, 1, 0);
    s->user_data = ur_tag(UrKind::Recv, &pins[0]);
    s = issuer.sqe();
    io_uring_prep_send(s, fd, "s", 1, MSG_NOSIGNAL);
    s->user_data = ur_tag(UrKind::Send, &pins[1]);
    issuer.submit_and_reap();
    assert(calls == 3 && !issuer.sq_ready());
    assert(issuer.for_each_cqe([](io_uring_cqe* e) {
        assert(e->res == 1);
        auto* id = ur_ptr<int>(e->user_data);
        assert(id == &pins[ur_kind(e->user_data) == UrKind::Send]);
        assert(--*id == 0);
    }) == 2);
    assert(byte == 'r' && !pins[0] && !pins[1]);
}

int poll_fault() {
    assert(++calls < 4);
    errno = scenario == "interrupted" ? EINTR : EIO;
    return -1;
}
}

extern "C" int __wrap_io_uring_submit(io_uring* r) { return enter(r); }
extern "C" int __real_io_uring_submit_and_get_events(io_uring*);
extern "C" int __wrap_io_uring_submit_and_get_events(io_uring* r) {
    if (!scenario.starts_with("native")) return enter(r);
    if (++calls == 1) {
        --r->sq.sqe_tail;
        int count = __real_io_uring_submit_and_get_events(r);
        ++r->sq.sqe_tail;
        assert(count == 1 && io_uring_sq_ready(r) == 1);
        return count;
    }
    if (scenario == "native-hard") return -EIO;
    if (calls == 2) return -EINTR;
    return __real_io_uring_submit_and_get_events(r);
}
extern "C" int __wrap_io_uring_submit_and_wait_timeout(io_uring* r, io_uring_cqe**, unsigned,
                                                      __kernel_timespec*, sigset_t*) {
    ++waits;
    return enter(r);
}
extern "C" int __wrap_epoll_wait(int, epoll_event*, int, int) { return poll_fault(); }
extern "C" int __wrap_epoll_pwait2(int, epoll_event*, int, const timespec*, const sigset_t*) {
    if (scenario == "fallback") { errno = ENOSYS; return -1; }
    return poll_fault();
}
extern "C" int __wrap_ppoll(pollfd* fds, nfds_t, const timespec*, const sigset_t*) {
    if (scenario == "invalid") { fds[0].revents = POLLNVAL; return 1; }
    return poll_fault();
}

int main(int argc, char** argv) {
    assert(argc >= 2);
    scenario = argv[1];
    Ring issuer;
    if (scenario.starts_with("native")) {
        assert(argc == 3);
        native(issuer, std::atoi(argv[2]));
        std::printf("PASS %s\n", argv[1]);
        return 0;
    }
    bind(issuer);
    EpollSet ep;
    EpollSet::Batch ev;
    if (scenario == "hard-enter" || scenario == "idle-enter") {
        if (scenario == "hard-enter") {
            auto* s = issuer.sqe();
            io_uring_prep_recv(s, -1, pins.data(), sizeof(int), 0);
            s->user_data = ur_tag(UrKind::Recv, pins.data());
        }
        issuer.submit_and_reap();
    } else if (scenario == "epoll") ep.wait(0);
    else if (scenario == "nested") ep.wait_into(ev);
    else if (scenario == "timed" || scenario == "fallback") ep.wait_ns(1000);
    else if (scenario == "mail" || scenario == "invalid") {
        g_ring_epoll_mode = true;
        assert(issuer.init(1));
        issuer.submit_and_wait_ns(1, 1000);
    } else if (scenario == "interrupted") {
        assert(ep.wait(0) == 0 && ep.wait_into(ev) == 0 && ep.wait_ns(1000) == -EINTR);
    } else if (scenario == "expired") {
        assert(issuer.submit_and_wait_ns(1, 1000) == -ETIME && waits == 1 && calls == 1);
    } else batch(issuer);
    std::printf("PASS %s\n", argv[1]);
}
