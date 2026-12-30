// Reproduce an interrupted S4 wait separately from a real timer return.
// The epoll set starts empty. No network sockets, listeners or clients.
#include <cassert>
#include <csignal>
#include <sys/time.h>
#include "src/net/epoll.h"

static volatile sig_atomic_t fired;
static void interrupt(int) { fired = 1; }

int main() {
    tomo::EpollSet set;
    assert(set.init());
    struct sigaction action{};
    action.sa_handler = interrupt;
    sigemptyset(&action.sa_mask);
    assert(!sigaction(SIGALRM, &action, nullptr));
    // Repeat until the waiter has actually been interrupted, even if it
    // was preempted between arming the timer and entering epoll_pwait2.
    itimerval alarm{{0, 1000}, {0, 1000}};
    assert(!setitimer(ITIMER_REAL, &alarm, nullptr));
    const auto interrupted = set.wait_ns(1000000000);
    itimerval disarm{};
    assert(!setitimer(ITIMER_REAL, &disarm, nullptr));
    assert(fired && interrupted == -EINTR);
    int elapsed;
    unsigned attempts = 0;
    do {
        elapsed = set.wait_ns(1000);
        ++attempts;
    } while (elapsed == -EINTR && attempts < 3);
    assert(!elapsed);
    const auto ready = eventfd(1, EFD_NONBLOCK | EFD_CLOEXEC);
    assert(ready >= 0 && set.add(ready, EPOLLIN, 42));
    const auto delivered = set.wait_ns(1000);
    assert(delivered == 1 && set.event(0).data.u64 == 42);
    assert(set.del(ready) && !close(ready));
    std::printf("PASS epoll interrupted=%d elapsed=%d attempts=%u ready=%d\n",
                interrupted, elapsed, attempts, delivered);
}
