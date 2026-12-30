// The kernel queues finished work and raises IORING_SQ_TASKRUN after that. An enter in between takes
// the work, and the flag stays up with nothing behind it. Such a flag must not keep a worker awake,
// and work that comes behind it must not be missed. First every order of the steps, then a real ring.
#include "src/net/uring.h"
#include <sys/socket.h>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <ctime>
#include <set>
#include <thread>
#include <vector>

using namespace tomo;

namespace {
// ---- Every order of the steps -----------------------------------------------------------------
enum Step : uint8_t { Look, Enter, Lower, Take, Return, Asleep };
struct State {
    uint8_t queued = 0, flag = 0, cq = 0, spent = 0, step = Look, waits = 0;
    uint8_t left[2] = {2, 2}, owes[2] = {0, 0};  // two senders: messages to go, flag not raised yet
    uint64_t key() const {
        uint64_t k = 0;
        for (unsigned v : {unsigned(queued), unsigned(flag), unsigned(cq), unsigned(spent), unsigned(step),
                           unsigned(waits), unsigned(left[0]), unsigned(left[1]), unsigned(owes[0]),
                           unsigned(owes[1])})
            k = k * 8 + v;
        return k;
    }
    bool quiet() const { return !left[0] && !left[1] && !owes[0] && !owes[1]; }
};

// One step of the worker. `rule`: a flag that an enter left up without bringing anything is spent.
bool worker(State& s, bool rule) {
    switch (s.step) {
        case Look:  // a pass handles what has come; without work it decides between an enter and a wait
            s.waits = !s.cq && !(s.flag && !(rule && s.spent));
            s.cq = 0;
            s.step = Enter;
            return true;
        case Enter: s.step = s.queued ? Lower : Return; return true;
        case Lower: s.flag = 0; s.step = Take; return true;
        case Take: s.cq += s.queued; s.queued = 0; s.step = Return; return true;
        case Return:
            if (s.waits && !s.cq) {
                s.step = s.queued ? Enter : Asleep;  // the wait looks at the queue, not at the flag
                return true;
            }
            s.spent = !s.cq && s.flag;
            s.step = Look;
            return true;
        case Asleep:
            if (!s.queued) return false;
            s.step = Enter;
            return true;
    }
    return false;
}
bool sender(State& s, int i) {
    if (s.owes[i]) {
        s.flag = 1;
        s.owes[i] = 0;
    } else if (s.left[i]) {
        --s.left[i];
        s.owes[i] = !s.queued;  // only the first in an empty queue raises the flag
        ++s.queued;
    } else {
        return false;
    }
    return true;
}
// How many reachable states there are, and from how many the worker never gets to sleep once all is quiet.
std::pair<size_t, size_t> explore(bool rule) {
    std::set<uint64_t> seen;
    std::vector<State> todo{State{}};
    seen.insert(todo[0].key());
    size_t awake = 0;
    while (!todo.empty()) {
        const State s = todo.back();
        todo.pop_back();
        // Work in the queue shows between two enters, or its sender is about to raise the flag.
        if (s.step == Look && s.queued) assert(s.flag || s.owes[0] || s.owes[1]);
        if (s.quiet()) {
            State t = s;
            unsigned looks = 0;
            while (worker(t, rule) && looks < 100) looks += t.step == Look;
            assert(looks == 100 || (t.step == Asleep && !t.queued && !t.cq));
            if (rule) assert(looks <= 3);  // what came, one enter that finds nothing, and the wait
            awake += looks == 100;
        }
        for (int who = 0; who < 3; ++who) {
            State t = s;
            if (!(who < 2 ? sender(t, who) : worker(t, rule))) continue;
            if (seen.insert(t.key()).second) todo.push_back(t);
        }
    }
    return {seen.size(), awake};
}

// ---- A real ring ------------------------------------------------------------------------------
uint64_t cpu_ns() {
    timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return t.tv_sec * 1'000'000'000ull + t.tv_nsec;
}
uint64_t wall_ns() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1'000'000'000ull + t.tv_nsec;
}
unsigned drain(Ring& r) {
    return r.for_each_cqe([](io_uring_cqe*) {});
}
bool up(Ring& r) { return IO_URING_READ_ONCE(*r.raw()->sq.kflags) & IORING_SQ_TASKRUN; }

void in_order(Ring& r) {
    int fd[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fd) == 0);
    auto arm = [&] {
        auto* s = r.sqe();
        assert(s);
        io_uring_prep_poll_add(s, fd[0], POLLIN);
        s->user_data = ur_tag(UrKind::DatabaseWake, nullptr);
        assert(r.submit_and_reap() == 1);
    };
    char c;
    arm();
    assert(!up(r) && !r.buffered_completion_ready() && !r.completion_service_needed());
    // The late flag of a message that was taken already.
    __atomic_fetch_or(r.raw()->sq.kflags, IORING_SQ_TASKRUN, __ATOMIC_SEQ_CST);
    assert(r.buffered_completion_ready() && r.long_yield_completion_ready());
    // It gets one enter. That brings nothing, and no longer keeps anybody awake.
    assert(!r.serve_completions());
    assert(up(r) && !r.buffered_completion_ready() && !r.long_yield_completion_ready());
    assert(r.completion_service_needed());  // a ring that nobody waits on is still looked at
    // The wait sleeps although the flag is up.
    const uint64_t cpu = cpu_ns(), wall = wall_ns();
    r.submit_and_wait_ns(1, 20'000'000);
    assert(wall_ns() - wall >= 19'000'000 && cpu_ns() - cpu < 10'000'000 && !drain(r));
    assert(up(r) && !r.buffered_completion_ready());
    // Work that comes behind the flag ends a wait at once, and lowers the flag.
    assert(write(fd[1], "x", 1) == 1);
    r.submit_and_wait_ns(1, 5'000'000'000);
    assert(r.buffered_completion_ready() && drain(r) == 1 && !up(r) && read(fd[0], &c, 1) == 1);
    // And it is found by the next enter of a ring that nobody waits on.
    arm();
    __atomic_fetch_or(r.raw()->sq.kflags, IORING_SQ_TASKRUN, __ATOMIC_SEQ_CST);
    assert(!r.serve_completions());
    assert(write(fd[1], "x", 1) == 1);
    assert(r.completion_service_needed() && r.serve_completions() && drain(r) == 1 && !up(r));
    assert(read(fd[0], &c, 1) == 1);
    // A flag that comes up after that is news again.
    arm();
    assert(write(fd[1], "x", 1) == 1);
    assert(r.buffered_completion_ready() && r.submit_and_reap() >= 0 && drain(r) == 1);
    assert(!r.buffered_completion_ready() && read(fd[0], &c, 1) == 1);
    close(fd[0]);
    close(fd[1]);
}

// One message at a time from another thread. When it is here and the sender is done, nothing is on its way.
void at_once(Ring& r) {
    std::atomic<uint64_t> want{0}, sent{0};
    std::atomic<bool> stop{false};
    std::thread peer([&] {
        Ring mine;
        assert(mine.init(8));
        for (uint64_t n = 0; !stop.load();) {
            if (want.load() == n) continue;
            assert(mine.msg_to(r, ur_tag(UrKind::Wake, nullptr)));
            mine.submit_and_reap();
            drain(mine);
            sent.store(++n);
        }
    });
    uint64_t rounds = 0, stale = 0, looks = 0;
    for (const uint64_t end = wall_ns() + 700'000'000; wall_ns() < end;) {
        want.store(++rounds);
        for (unsigned got = 0; !got || sent.load() != rounds;) {
            r.submit_and_reap();
            got += drain(r);
        }
        stale += up(r);
        for (unsigned again = 0; r.buffered_completion_ready(); ++again) {
            assert(again < 2);
            r.submit_and_reap();
            ++looks;
        }
    }
    stop = true;
    peer.join();
    std::printf("PASS %lu messages, %lu times the flag stayed up behind the last one, %lu enters for that\n",
                rounds, stale, looks);
}
}  // namespace

int main() {
    const auto [states, never] = explore(true);
    const auto [before, spins] = explore(false);
    assert(!never && spins);
    std::printf("PASS every order: %zu states, all of them get to sleep; without the rule %zu of %zu never do\n",
                states, spins, before);
    Ring r;
    if (!r.init(64) || r.wake_fd() >= 0 || !r.deferred()) {
        std::puts("NOT CHECKED: no ring with deferred work here");
        return 0;
    }
    in_order(r);
    std::puts("PASS a flag with nothing behind it: one enter, then sleep; work behind it is found");
    at_once(r);
}
