// The diagnostic build must match an actual submit to exactly one
// return. There is no polling policy in this image.
#include "src/net/uring.h"
#include "src/net/epoll.h"
#include <cassert>
#include <cstdio>
#include <thread>
#include <barrier>
using namespace tomo;

static void select_one(ParkSample& sample, uint64_t stamp) {
    for (unsigned i = 0; i < 2 * kGenthreadExBatchOps; ++i)
        if (sample.begin(stamp)) return;
    std::abort();
}
static void replay() {
    ParkSample sample;
    unsigned clocks = 0, parks = 0;
    // Cross low-word rollover. All gaps in each group are the same,
    // despite different transit times and correlated long returns.
    uint64_t stamp = UINT32_MAX - 1000ull;
    for (unsigned us : {10, 10, 500, 10, 10, 3, 6, 3, 487, 4088, 3}) {
        unsigned selected = 0;
        for (unsigned k = 0; k < kGenthreadExBatchOps; ++k) {
            ++parks;
            if (!sample.begin(stamp)) continue;
            ++selected;
            auto id = sample.offer();
            auto submit = [&] { ++clocks; return stamp + 1000; };
            auto tag = sample.submit(id, submit);
            assert(tag && !sample.submit(id, submit));
            ++clocks;
            sample.finish(stamp + 1000 + us * 1000, tag, false);
            assert(sample.latest_ns == us * 1000);
        }
        assert(selected == 1);
        stamp += 10000000;
    }
    assert(clocks == 2 * parks / kGenthreadExBatchOps);
    assert(sample.matched == 11 && sample.raw_max_ns == 4088000);
    select_one(sample, stamp);
    const auto stale = sample.submit(sample.offer(), [&]{ return stamp + 2; });
    sample.finish(stamp + 6000000, 0, true); // unrelated socket
    select_one(sample, stamp);
    sample.submit(sample.offer(), [&]{ return stamp + 3; });
    sample.finish(stamp + 6000, stale, false);
    select_one(sample, stamp);
    auto valid = sample.submit(sample.offer(), [&]{ return stamp + 1; });
    sample.finish(stamp + 10, valid, true); // mixed return
    select_one(sample, stamp);
    sample.finish(stamp + 2000, 0, false); // no waker
    assert(sample.matched == 11 && sample.ambiguous == 3 && sample.missing == 1);
    assert(sample.latest_ns == 3000 && sample.raw_max_ns == 5999998 &&
           sample.episode_max_ns == 6000000);
    std::puts("PASS gaps, clock wrap, stale, mixed, socket, timer, raw maxima and two clocks/block");
}
static void concurrent() {
    ParkSample sample;
    select_one(sample, 1);
    auto id = sample.offer();
    std::barrier gate(3);
    std::atomic<unsigned> clocks{};
    uint64_t a, b;
    auto send = [&](uint64_t& tag) {
        gate.arrive_and_wait();
        tag = sample.submit(id, [&] { ++clocks; return 3; });
    };
    std::thread first(send, std::ref(a)), second(send, std::ref(b));
    gate.arrive_and_wait();
    first.join();
    second.join();
    assert(clocks == 1 && bool(a) != bool(b));
    sample.finish(5, a | b, false);
    assert(sample.matched == 1 && sample.latest_ns == 2);
    std::puts("PASS simultaneous issuers stamp once");
}
static void real(bool epoll) {
    g_ring_epoll_mode = epoll;
    Ring source, target;
    EpollSet ep;
    assert(source.init(8) && target.init(8));
    target.bind_entry_counters(epoll, false);
    if (epoll) {
        assert(ep.init() && ep.add(target.wake_fd(), EPOLLIN, ur_tag(UrKind::Wake, nullptr)));
    }
    select_one(target.sample(), ParkSample::clock_ns());
    assert(source.msg_to(target, ur_tag(UrKind::Wake, nullptr)));
    if (!epoll) assert(target.sample().offer()); // only queued
    assert(source.submit() >= 0 && !target.sample().offer());
    const auto n = epoll ? ep.wait(kParkNetMs) : target.submit_and_wait();
    assert(epoll ? n == 1 : n >= 0);
    target.finish_sample(n, epoll);
    assert(target.sample().matched == 1);
    assert(target.for_each_cqe([](io_uring_cqe* e) { assert(ur_kind(e->user_data) == UrKind::Wake); }) == 1);
    std::puts(epoll ? "PASS matched eventfd wake" : "PASS matched uring wake");
}
int main() {
    replay();
    concurrent();
    for (bool epoll : {false, true}) real(epoll);
}
