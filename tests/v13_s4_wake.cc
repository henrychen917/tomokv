// No server. Fault the issuer after its SQ fills and use the kernel for both
// the target wait and the completion, including the negative MSG_RING case.
#include "src/core/thread.h"
#include "src/core/step_wait.h"
#include "src/core/fused_boot_gate.h"
#include <barrier>
#include <cassert>
#include <cstdio>
#include <thread>
using namespace tomo;

namespace {
io_uring* refuse;
int interrupt_fd = -1;
unsigned refusals, errors;
void check(bool ok, const char* name) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    errors += !ok;
}
}

extern "C" int __real_io_uring_submit(io_uring*);
extern "C" int __wrap_io_uring_submit(io_uring* ring) {
    if (ring == refuse) {
        ++refusals;
        return -EAGAIN;
    }
    return __real_io_uring_submit(ring);
}

extern "C" int __real_io_uring_submit_and_get_events(io_uring*);
extern "C" int __wrap_io_uring_submit_and_get_events(io_uring* ring) {
    if (ring == refuse) {
        ++refusals;
        return -EAGAIN;
    }
    return __real_io_uring_submit_and_get_events(ring);
}

extern "C" ssize_t __real_write(int, const void*, size_t);
extern "C" ssize_t __wrap_write(int fd, const void* data, size_t bytes) {
    if (fd == interrupt_fd) {
        interrupt_fd = -1;
        errno = EINTR;
        return -1;
    }
    return __real_write(fd, data, bytes);
}

static unsigned collect(Ring& target, uint64_t tag) {
    unsigned found = 0;
    target.submit_and_wait(1, 1);
    target.for_each_cqe([&](io_uring_cqe* c) {
        assert(c->res == 0 && c->user_data == tag);
        ++found;
    });
    return found;
}

static void refused(bool tracked, bool snapshot, bool negative) {
    g_ring_epoll_mode = false;
    Ring source, target;
    if (tracked) source.track_owned_completions();
    assert(source.init(8) && target.init(8));
    ThreadCtx owner;
    owner.init(0, Role::Ifid, 1, 0);
    owner.set_ring(&target);
    owner.arm_blocked();
    LoopSignals signals{};
    const uint64_t tag = snapshot ? ur_tag(UrKind::SnapshotStart, &owner)
                                  : ur_tag(UrKind::Wake, nullptr);
    auto& sq = source.raw()->sq;
    if (!negative) {
        while (io_uring_sq_space_left(source.raw())) {
            auto* s = source.sqe();
            assert(s);
            io_uring_prep_nop(s);
            s->user_data = 0;
        }
        refuse = source.raw();
    }
    const auto before = sq.sqe_tail;
    const auto old = refusals;
    bool accepted = true;
    if (snapshot) accepted = source.msg_to(target, tag);
    else send_wake(source, signals, owner.ring());
    refuse = nullptr;
    if (negative) {
        assert(before + 1 == sq.sqe_tail);
        auto& s = sq.sqes[before & sq.ring_mask];
        assert(s.opcode == IORING_OP_MSG_RING);
        s.fd = -1;  // real EBADF, no copy on the target
    } else assert(refusals > old);
    assert(source.submit_and_reap() >= 0);
    if (negative) {
        source.submit_and_wait(1, 1);
        assert(io_uring_cq_ready(source.raw()) == 1);
        assert(source.raw()->cq.cqes[*source.raw()->cq.khead & source.raw()->cq.ring_mask].res < 0);
    }
    source.for_each_cqe([](io_uring_cqe*) {});
    assert(!source.owned_completions());
    const auto n = collect(target, tag);
    std::printf("tracked=%d snapshot=%d negative=%d accepted=%d counted=%llu received=%u ",
                tracked, snapshot, negative, accepted, (unsigned long long)signals.wakes_sent, n);
    check(accepted && (snapshot || signals.wakes_sent == 1) && n == 1,
          snapshot ? "P15 epoch tag" : negative ? "O06 negative CQE" : "O06/P15 full SQ");
}

// The target's completion queue is full. No message may be lost: the kernel keeps what does not fit,
// and the last wake still ends a sleep after everything before it has been taken.
static void full_queue(bool direct) {
    g_ring_epoll_mode = false;
    Ring source, target;
    assert(source.init(8) && target.init(8));
    const unsigned room = target.raw()->cq.ring_entries, sent = 4 * room + 1;
    const auto tag = ur_tag(UrKind::Wake, nullptr);
    for (unsigned i = 0; i < sent; ++i) {
        if (direct) target.interrupt();
        else assert(source.msg_to(target, tag) && source.submit_and_reap() >= 0);
        source.for_each_cqe([](io_uring_cqe* c) { assert(c->res == 0); });
    }
    unsigned got = 0, first = 0;
    for (unsigned pass = 0; pass < sent && got < sent; ++pass) {
        assert(target.submit_and_wait(1, 1) >= 0);  // -ETIME: asleep with a message outstanding
        got += target.for_each_cqe([&](io_uring_cqe* c) { assert(c->res == 0 && c->user_data == tag); });
        if (!pass) first = got;
    }
    std::printf("queue=%u sent=%u first pass=%u received=%u ", room, sent, first, got);
    check(first < sent && got == sent && target.submit_and_wait(1, 1) == -ETIME,
          direct ? "full message queue, direct wakes" : "full message queue, batched wakes");
}

static void epoll() {
    g_ring_epoll_mode = true;
    Ring source, target;
    assert(source.init(8) && target.init(8));
    const auto tag = ur_tag(UrKind::SnapshotStart, &source);
    for (bool full : {false, true}) {
        if (full) {
            const uint64_t high = UINT64_MAX - 1;
            assert(write(target.wake_fd(), &high, sizeof(high)) == sizeof(high));
        } else interrupt_fd = target.wake_fd();
        const bool accepted = source.msg_to(target, tag);
        assert(interrupt_fd == -1);
        pollfd fd{target.wake_fd(), POLLIN, 0};
        const int ready = poll(&fd, 1, 0);
        const auto count = collect(target, tag);
        check(accepted && ready == 1 && count == 1,
              full ? "P15 already readable eventfd" : "P15 interrupted eventfd");
    }
}

static void race(bool epoll) {
    g_ring_epoll_mode = epoll;
    ThreadCtx owner;
    owner.init(0, Role::Ifid, 2, 0);
    assert(owner.init_task_inbox_local_fused());
    Ring target;
    assert(target.init(8));
    owner.set_ring(&target);
    std::barrier rendezvous(3);
    auto producer = [&](unsigned from) {
        Ring source;
        assert(source.init(8));
        LoopSignals sig{};
        for (unsigned at = 0; at < 3; ++at) {
            rendezvous.arrive_and_wait();
            assert(owner.post_task(from, {nullptr, at, 0, nullptr}, source, sig));
            assert(source.submit_and_reap() >= 0);
            rendezvous.arrive_and_wait();
            rendezvous.arrive_and_wait();
        }
    };
    std::thread first(producer, 0), second(producer, 1);
    for (unsigned at = 0; at < 3; ++at) {
        if (at == 2) owner.arm_blocked();
        rendezvous.arrive_and_wait();
        if (at == 1) owner.arm_blocked();
        const bool found = at && owner.any_fused_inbound();
        rendezvous.arrive_and_wait();
        if (!at) owner.arm_blocked();
        assert(owner.any_fused_inbound());
        unsigned messages = 0;
        if (at) messages = collect(target, ur_tag(UrKind::Wake, nullptr));
        assert(!at || found || messages);
        if (at == 2) assert(messages == 2);
        owner.clear_blocked();
        assert(owner.drain_tasks([&](Task t) { assert(t.op_id == at); }) == 2);
        assert(!owner.any_fused_inbound());
        rendezvous.arrive_and_wait();
    }
    first.join();
    second.join();
    check(true, epoll ? "O05 two epoll wakers" : "O05 two uring wakers");
}

static void stop(bool epoll) {
    g_ring_epoll_mode = epoll;
    SignalDoorbell stop;
    Ring target;
    assert(stop.init() && target.init(8));
    signal_doorbell_notify();
    assert(target.submit_and_wait(1, kParkNetMs) > -1);
    if (!epoll) {
        assert(target.for_each_cqe([](io_uring_cqe* c) {
            assert(ur_kind(c->user_data) == UrKind::Shutdown && c->res == POLLIN);
        }) == 1);
    }
    check(signal_doorbell_wait(0), epoll ? "O16 epoll sticky stop" : "O16 uring sticky stop");
}

// Every door of the list: the look before sleeping sees it, and raising it wakes a sleeper. A door
// that is added to the list without a case here does not compile (-Werror=switch in the recipe).
static void doors() {
    g_ring_epoll_mode = false;
    Ring source, target;
    assert(source.init(8) && target.init(8));
    ThreadCtx owner, other;
    owner.init(0, Role::Ifid, 2, 0);
    other.init(1, Role::Ifid, 2, 0);
    assert(owner.init_task_inbox_local_fused() && other.init_task_inbox_local_fused());
    owner.set_ring(&target);
    other.set_ring(&source);
    for (unsigned d = 0; d < unsigned(Door::Count); ++d) {
        assert(!owner.any_fused_inbound());
        owner.arm_blocked();
        switch (Door(d)) {
        case Door::Ready:
            owner.post_ready(other, source, 3);
            break;
        case Door::Task:
            assert(owner.post_task(1, {nullptr, 0, 0, nullptr}, source, other.sig()));
            break;
        case Door::Client:
            assert(owner.post<Door::Client>(other, source, nullptr) == Posted::Yes);
            break;
        case Door::Release:
            assert(owner.post<Door::Release>(other, source, {7, nullptr}) == Posted::Yes);
            break;
        case Door::Transfer:
            assert(owner.post_client_transfer(1, {}, source, other.sig()));
            break;
        case Door::Owner:
            assert(owner.raise<Door::Owner>(other) && !owner.raise<Door::Owner>(other));
            break;
        case Door::Room:
            owner.signal_task_room(&other);
            break;
        case Door::Count: break;
        }
        assert(owner.any_door_up() && owner.any_fused_inbound());
        assert(source.submit_and_reap() >= 0);
        assert(collect(target, ur_tag(UrKind::Wake, nullptr)) == 1);
        owner.clear_blocked();
        owner.ready().take(0);
        owner.drain_tasks([](auto) {});
        owner.drain_clients([](auto) {});
        owner.drain_releases([](auto) {});
        owner.drain_client_transfers([](auto) {});
        fused_owner_bells[0].runnable.store(false);
        owner.take_task_room();
    }
    check(true, "every door is seen before sleeping and sends a message");
}

// A full channel. The refusal wakes the owner once, however often the producer tries. Emptying the
// channel raises the producer's own door Room and wakes it.
template <Door D>
static void full_channel(const char* name, auto drain) {
    g_ring_epoll_mode = false;
    Ring source, target;
    source.track_owned_completions();
    target.track_owned_completions();
    assert(source.init(8) && target.init(8));
    ThreadCtx owner, producer;
    owner.init(0, Role::Ifid, 2, 0);
    producer.init(1, Role::Ifid, 2, 0);
    assert(owner.init_task_inbox_local_fused() && producer.init_task_inbox_local_fused());
    owner.set_ring(&target);
    producer.set_ring(&source);
    const auto tag = ur_tag(UrKind::Wake, nullptr);
    for (unsigned round = 0; round < 3; ++round) {
        unsigned posted = 0;
        while (owner.post<D>(producer, source, {}) == Posted::Yes) ++posted;
        assert(posted);
        // The owner takes the door and has not looked yet; the producer asks in between.
        owner.arm_blocked();
        const auto before = producer.sig().wakes_sent;
        for (unsigned again = 0; again < 5; ++again)
            assert(owner.post<D>(producer, source, {}) == Posted::Kept);
        assert(producer.sig().wakes_sent == before);  // its door is up already
        owner.clear_blocked();
        assert(!producer.any_fused_inbound());
        producer.arm_blocked();
        assert(drain(owner) == posted);
        assert(target.submit_and_reap() >= 0 && collect(source, tag) == 1);
        assert(producer.any_fused_inbound() && producer.take_task_room());
        producer.clear_blocked();
        assert(!producer.any_fused_inbound() && !owner.any_fused_inbound());
        target.submit_and_reap();
        target.for_each_cqe([](io_uring_cqe*) {});
        assert(!drain(owner) && !producer.any_fused_inbound());  // nobody asked: no news
    }
    check(true, name);
}

static void refused_enter() {
    g_ring_epoll_mode = false;
    Ring source, target;
    source.track_owned_completions();
    assert(source.init(8) && target.init(8));
    const auto tag = ur_tag(UrKind::Wake, nullptr);
    assert(source.msg_to(target, tag));
    refuse = source.raw();
    assert(source.submit() == -EAGAIN);
    refuse = nullptr;
    assert(collect(target, tag) == 1);
    assert(source.submit_and_wait() >= 0);
    assert(source.for_each_cqe([](io_uring_cqe* e){ assert(!e->res); }) == 1);
    assert(!source.owned_completions() && !collect(target, tag));
    check(true, "O06 rejected staged submit delivered exactly once");
}

static void boot_stop() {
    SignalDoorbell stop;
    assert(stop.init());
    FusedBootGate gate(2);
    std::atomic<bool> cancelled{false};
    assert(gate.arrive_loaded(0, true, {}));
    std::thread waiter([&]{ assert(!gate.wait_until_ready(0, cancelled)); });
    // Leave the second arrival absent. Only the signal fd can release main.
    signal_doorbell_notify();
    assert(!gate.wait_loaded(cancelled));
    waiter.join();
    assert(gate.gave_up() == 1);
    check(true, "K.S4 interrupted boot with a missing worker");
}

int main() {
    boot_stop();
    doors();
    full_channel<Door::Client>("a full client channel tells its producer when it has room",
                               [](auto& w) { return w.drain_clients([](auto) {}); });
    full_channel<Door::Release>("a full loan channel tells its producer when it has room",
                                [](auto& w) { return w.drain_releases([](auto) {}); });
    refused_enter();
    for (bool tracked : {false, true}) {
        refused(tracked, false, false);
        refused(tracked, false, true);
    }
    refused(false, true, false);
    for (bool direct : {false, true}) full_queue(direct);
    epoll();
    for (bool mode : {false, true}) {
        race(mode);
        stop(mode);
    }
    AwakeSpell spell;
    spell.cost = 5000;
    check(!spell.begin(1, 0, 0) && !spell.until, "K.S4/O16 first empty pass");
    return errors != 0;
}
