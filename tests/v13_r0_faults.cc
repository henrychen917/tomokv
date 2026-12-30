// Private relink only. Arm on the thread inside cfgfix_rebind, never at boot.
// Sizes are those of the frozen c1/R0/Listeners objects, including the
// make_shared header. A different size will miss the required positive trace.
#include <atomic>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <sys/resource.h>

namespace {
struct Visit {
    unsigned queries = 0, states = 0, arrays = 0, injected = 0;
    size_t pending_bytes = 0;
};
thread_local Visit* active;
std::atomic<bool> used{false};

bool inject(const char* site) {
    const char* requested = std::getenv("TOMO_R0_FAULT");
    if (!requested || std::strcmp(requested, site) || used.exchange(true)) return false;
    ++active->injected;
    return true;
}

struct Scope {
    Visit counts;
    const char* image;
    explicit Scope(const char* name) : image(name) {
        if (active) std::abort();
        active = &counts;
    }
    ~Scope() {
        active = nullptr;
        std::fprintf(stderr, "R0-visit %s %u %u %u %u\n", image, counts.queries,
                     counts.states, counts.arrays, counts.injected);
    }
};
}  // namespace

extern "C" int __real_getrlimit(__rlimit_resource_t, rlimit*);
extern "C" int __wrap_getrlimit(__rlimit_resource_t resource, rlimit* limit) {
    if (!active || resource != RLIMIT_NOFILE) return __real_getrlimit(resource, limit);
    ++active->queries;
    if (inject("limit")) {
        errno = EIO;
        return -1;
    }
    if (inject("overflow")) {
        limit->rlim_max = limit->rlim_cur = rlim_t(INT_MAX) + 1;
        return 0;
    }
    int rc = __real_getrlimit(resource, limit);
    if (!rc) active->pending_bytes = limit->rlim_cur * 24;
    return rc;
}

extern "C" void* __real__Znwm(size_t);
extern "C" void* __wrap__Znwm(size_t size) {
    if (active && (size == 0x10c28 || size == 0x10818)) {
        ++active->states;
        if (inject("state")) throw std::bad_alloc();
    }
    return __real__Znwm(size);
}

extern "C" void* __real__Znam(size_t);
extern "C" void* __wrap__Znam(size_t size) {
    if (active) {
        if (!size || size != active->pending_bytes) std::abort();
        ++active->arrays;
        if (inject("Pending")) throw std::bad_alloc();
    }
    return __real__Znam(size);
}

// Only the four t_server callers are intercepted. Keep the real C++ argument
// types and use the linker names from nm on the four independent namespaces.
#define REBIND_ARGS(ns) ns::Server& server, unsigned caller, unsigned short port, \
                         const std::string& bind, std::string& error, int aof
#define WRAP_REBIND(ns, name)                                                   \
    namespace ns { class Server; }                                              \
    extern "C" bool __real_##name(REBIND_ARGS(ns));                             \
    extern "C" bool __wrap_##name(REBIND_ARGS(ns)) {                            \
        Scope scope(#ns);                                                       \
        return __real_##name(server, caller, port, bind, error, aof);            \
    }
WRAP_REBIND(tomo, _ZN4tomo13cfgfix_rebindERNS_6ServerEjtRKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEERS7_i)
WRAP_REBIND(tomo_db0, _ZN8tomo_db013cfgfix_rebindERNS_6ServerEjtRKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEERS7_i)
WRAP_REBIND(tomo_strict, _ZN11tomo_strict13cfgfix_rebindERNS_6ServerEjtRKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEERS7_i)
WRAP_REBIND(tomo_strict_db0, _ZN15tomo_strict_db013cfgfix_rebindERNS_6ServerEjtRKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEERS7_i)
