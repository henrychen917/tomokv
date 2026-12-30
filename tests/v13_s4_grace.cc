// Advance only the supervisor's monotonic clock. No timed sleep or server.
#include "src/core/server.h"
#include <cassert>
#include <cstdio>
using namespace tomo;

static time_t extra;
extern "C" int __real_clock_gettime(clockid_t, timespec*);
extern "C" int __wrap_clock_gettime(clockid_t which, timespec* result) {
    const int rc = __real_clock_gettime(which, result);
    if (!rc && which == CLOCK_MONOTONIC) result->tv_sec += extra;
    return rc;
}

int main() {
    Server server;
    auto& map = server.databases();
    assert(map.bind_workers(8, &server));
    assert(map.swap(0, 1) && map.swap(0, 1));
    for (unsigned i = 0; i < 8; ++i)
        if (i != 1) map.quiescent(server, i);
    map.monitor(server);
    assert(map.reclamation_pending());
    extra = Server::kShutdownSaveWaitNs / 1000000000 + 1;
    map.monitor(server);
    assert(map.reclamation_pending());
    map.quiescent(server, 1);
    map.monitor(server);
    assert(!map.reclamation_pending());
    std::puts("PASS delayed map ACK retains the map beyond the reporting interval and reclaims after ACK");
}
