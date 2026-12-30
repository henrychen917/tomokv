// Exercise the reduced first-use reservation. Never initialize a worker, bind a port,
// change a process limit or enter a successful reconfiguration rendezvous.
#include "src/core/io_loop.h"
#include <climits>
#include <cstdio>
#include <sys/resource.h>

namespace {
using namespace tomo;
enum class Fault { None, Limit, Overflow, State, Pending };
struct Trace {
    Fault fault = Fault::None;
    unsigned limits = 0, states = 0, arrays = 0;
    bool armed = false;
} trace;

void check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL %s (limit=%u state=%u Pending=%u)\n",
                 what, trace.limits, trace.states, trace.arrays);
    std::exit(1);
}

void arm(Fault site) { trace = {site, 0, 0, 0, true}; }

void verify(unsigned queries, unsigned states, unsigned arrays) {
    trace.armed = false;
    check(trace.limits == queries && trace.states == states && trace.arrays == arrays,
          "unexpected reservation path");
}

constexpr auto reserve = "ERR could not reserve listener state";

void reservation(Fault site, int change) {
    auto server = std::make_unique<Server>();
    const auto port = server->cfg().port;
    const std::string address = server->cfg().bind_addr;
    const std::string next = change == 0 ? "127.0.0.2" : address;
    std::string error;
    error.reserve(std::strlen(reserve));
    check(!server->aof().configured() && !server->nthreads(), "unexpected initial state");
    arm(site);
    if (site == Fault::State) {
        const bool result = cfgfix_rebind(*server, 0, change == 1 ? port + 1 : port, next,
                                          error, change == 2 ? 1 : -1);
        verify(0, 1, 0);
        check(!result && error == reserve, "reservation diagnostic");
        check(!cfgfix_control_busy(*server) && !server->aof().configured() &&
              port == server->cfg().port && address == server->cfg().bind_addr, "rollback");
        error.clear();
        arm(Fault::None);
    }
    // With no workers stop at the reservation boundary on success. The live
    // suite drives the remaining socket, barrier and AOF work on real owners.
    check(listener_reserve(*server, error) && error.empty(), "state reservation");
    verify(0, 1, 0);
    for (Fault later : {Fault::Limit, Fault::Overflow}) {
        arm(later);
        check(listener_reserve(*server, error) && error.empty(), "reuse after success");
        verify(0, 0, 0);
    }
    std::printf("change=%s fault=%s reuse=2 %s\n",
                change == 0 ? "bind" : change == 1 ? "port" : "appendonly",
                site == Fault::Limit ? "limit" : site == Fault::Overflow ? "overflow" :
                site == Fault::State ? "state" : "Pending",
                site == Fault::State ? reserve : "reservation succeeded, removed site never reached");
}

void prior_checks() {
    auto server = std::make_unique<Server>();
    const auto port = server->cfg().port;
    const std::string address = server->cfg().bind_addr;
    std::string error;
    check(cfgfix_control_begin(*server), "control begin");
    arm(Fault::Limit);
    check(cfgfix_rebind(*server, 0, port, address, error, 0) && error.empty(), "no-op");
    check(!cfgfix_rebind(*server, 0, port, address, error, 1) &&
              error == "listener control path is busy", "control priority");
    verify(0, 0, 0);
    check(cfgfix_control_busy(*server), "control owner lost");
    cfgfix_control_end(*server);
    std::puts("no-op and busy priority passed");
}
}  // namespace

extern "C" int __real_getrlimit(__rlimit_resource_t, rlimit*);
extern "C" int __wrap_getrlimit(__rlimit_resource_t resource, rlimit* limit) {
    if (!trace.armed || resource != RLIMIT_NOFILE) return __real_getrlimit(resource, limit);
    ++trace.limits;
    if (trace.fault == Fault::Limit) {
        errno = EIO;
        return -1;
    }
    limit->rlim_max = limit->rlim_cur = trace.fault == Fault::Overflow
                                            ? rlim_t(INT_MAX) + 1 : rlim_t(FD_SETSIZE);
    return 0;
}

extern "C" void* __real__Znwm(size_t);
extern "C" void* __wrap__Znwm(size_t size) {
    if (trace.armed && size >= 4096) {
        ++trace.states;
        if (trace.fault == Fault::State) throw std::bad_alloc();
    }
    return __real__Znwm(size);
}

extern "C" void* __real__Znam(size_t);
extern "C" void* __wrap__Znam(size_t size) {
    if (trace.armed) {
        ++trace.arrays;
        if (trace.fault == Fault::Pending || trace.fault == Fault::Overflow)
            throw std::bad_alloc();
    }
    return __real__Znam(size);
}

extern "C" int __wrap_socket(int, int, int) {
    check(false, "unexpected socket call");
    return -1;
}

int main() {
    prior_checks();
    for (int change : {0, 1, 2})
        for (auto site : {Fault::Limit, Fault::Overflow, Fault::State, Fault::Pending})
            reservation(site, change);
}
