// Register real pages but drive returns explicitly so that a stalled
// request, duplicate bid and a delayed terminal CQE are deterministic.
#include "src/net/recv_ring_control.h"
#include <cassert>
#include <vector>

namespace {
using namespace tomo;
struct Fixture {
    io_uring ring{};
    RecvBufferRing pool;
    RecvRingControl state;
    const unsigned cap;

    explicit Fixture(unsigned bound) : cap(bound) {
        assert(!io_uring_queue_init(bound, &ring, 0));
        assert(!pool.setup(&ring, cap, kRbufInitial, 0, 1));
        state.size = state.pages_added = 1;
    }
    ~Fixture() {
        assert(!state.pending && !pool.pinned());
        io_uring_queue_exit(&ring);
    }
    void pass() {
        pool.publish();
        const auto before = state.size.load();
        state.pass(pool, cap);
        assert(state.size && state.size <= 2 * before && state.size <= cap);
        assert(state.size == state.pages_added - state.pages_released);
    }
    void resident() {
        std::vector<unsigned char> vec(cap);
        assert(!mincore(pool.data(0), cap * kRbufInitial, vec.data()));
        for (unsigned i = 0; i < cap; ++i)
            assert(bool(vec[i] & 1) == pool.provided(i));
    }
    void give(unsigned bid) {
        pool.take(bid);
        state.release(pool, bid);
    }
    // A pass never returns a page which was already retired.
    void round(unsigned demand) {
        for (unsigned i = 0; i < demand; ++i) state.short_arrival();
        for (unsigned i = 0; i < cap; ++i)
            if (pool.provided(i)) give(i);
        pass();
    }
};

void turns() {
    Fixture f(64);
    auto& s = f.state;
    for (unsigned n = 1; n < f.cap; n *= 2) {
        f.round(60);
        assert(s.size == n * 2);
    }
    for (int i = 0; i < 4; ++i) {
        f.round(3);
        assert(s.size == 64 && s.goal == 64);
        f.round(60);
        assert(s.size == 64 && s.goal == 64);
    }
    f.round(3);
    assert(s.goal == 64);
    // One busy page cannot cover the next circulation. In particular
    // the parked last bid remains readable after the request terminates.
    f.pool.take(63);
    auto pin = f.pool.slice_new(63, 0, 1);
    *f.pool.data(63) = 'z';
    for (unsigned i = 0; i < 128; ++i) f.give(i % 63);
    f.pass();
    assert(s.goal == 64 && s.stalled == 1 && *f.pool.data(63) == 'z');
    s.release(f.pool, f.pool.slice_free(pin));
    f.pass();
    assert(s.size == 64 && s.goal == 32);
    f.round(3);
    assert(s.size == 32);
    f.resident();
    f.round(60);
    assert(s.size == 64);
    f.resident();
    std::printf("PASS alternating 3/60, distinct returns and recovery, pages=%lu returns=%lu\n",
                s.size.load(), s.returns.load());
}

void saturated() {
    Fixture f(2048);
    auto& s = f.state;
    std::vector<uint64_t> clients(4096);
    for (auto& stamp : clients) s.post(stamp);
    for (unsigned i = 1; i <= 11; ++i) {
        f.pass();
        assert(s.size == (1u << i) && s.grows == i && s.pending == clients.size());
    }
    f.resident();
    const auto turn = s.turn;
    for (auto& stamp : clients) s.settle(stamp, true);
    f.give(0);
    f.pass();
    assert(s.turn == turn && !s.pending && s.shorts == clients.size());
    for (unsigned i = 1; i < f.cap; ++i) f.give(i);
    f.pass();
    assert(s.turn == turn + 1 && s.peak_demand == clients.size());
    std::printf("PASS clients=%zu growth=%lu resident=%lu delayed=%lu pending=%lu\n",
                clients.size(), s.grows.load(), s.size.load(), s.shorts.load(), s.pending.load());
}

void audit() {
    Fixture f(64);
    auto& s = f.state;
    uint64_t a = 0, b = 0;
    s.post(a);
    s.post(b);
    s.idle();
    assert(s.pending == 2 && !s.active && s.size == 1);
    s.settle(a, true);
    s.settle(b, false);
    f.round(1);
    assert(!s.pending && s.size == 1 && s.peak_demand == 1 && s.shorts == 2);
    std::puts("PASS delayed bridge and cancellation across idle left no new demand");
}
}
int main() {
    turns();
    audit();
    saturated();
}
