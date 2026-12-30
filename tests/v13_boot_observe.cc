// Observe real owner loads. Block the final owner until every other one has
// returned from this load. Capture deallocation of the actual plan object.
#include "src/core/server.h"
#include "src/core/hw_facts.h"
#include <chrono>
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>

namespace {
using namespace tomo;
bool want(const char* name) {
    auto* selected = std::getenv("BOOT_TEST");
    return selected && std::strcmp(name, selected) == 0;
}
struct Observer {
    std::atomic<const void*> address{};
    std::atomic<unsigned> others{0};
    std::atomic<bool> held{}, early{}, released{};

    template<class Plan, class Load>
    bool load(const Plan& plan, Server& s, ThreadCtx& t, std::string& error, Load next) {
        if (want("replace") && t.id() == 0) {
            const auto path = aof_file_path(s.cfg());
            std::filesystem::copy_file(path, path + ".other");
            std::filesystem::rename(path + ".other", path);
            std::fprintf(stderr, "replaced increment during replay\n");
        }
        if (!want("plans")) return next(plan, s, t, error);
        address.store(&plan);
        if (t.id() + 1 < s.nthreads()) {
            bool ok = next(plan, s, t, error);
            ++others;
            return ok;
        }
        auto stop = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (others + 1 < s.nthreads()) {
            if (std::chrono::steady_clock::now() > stop) std::abort();
            std::this_thread::yield();
        }
        bool ok = next(plan, s, t, error);
        held.store(ok && !early && others > 0);
        return ok;
    }
    void observe(void* ptr) {
        if (ptr && address == ptr && !released.exchange(true)) early.store(!held);
    }
    bool passed() const { return held && !early && released; }
} snapshot, increment;
}

extern "C" bool __real__ZN9tomokv_hw6detectEv();
extern "C" bool __wrap__ZN9tomokv_hw6detectEv() {
    if (!__real__ZN9tomokv_hw6detectEv()) return false;
    if (want("project16") || want("project129")) {
        // The process snapshot is mutable during detect, before publication.
        auto& f = const_cast<tomokv_hw::Facts&>(tomokv_hw::facts());
        f.cpu_quota.reset();
        f.placement = {};
        const int count = want("project16") ? 16 : kMaxThreads + 1;
        for (int id = 0; id < count; ++id) {
            f.placement.usable.push_back(id);
            f.placement.siblings.push_back({id});
        }
    }
    return true;
}

#define NAME2(prefix, symbol) prefix##symbol
#define NAME(prefix, symbol) NAME2(prefix, symbol)
#define WRAP_LOADER(symbol, Type, observation)                                                     \
    extern "C" bool NAME(__real_, symbol)(const Type&, Server&, ThreadCtx&, std::string&);            \
    extern "C" bool NAME(__wrap_, symbol)(const Type& p, Server& s, ThreadCtx& t, std::string& e) {   \
        return observation.load(p, s, t, e, NAME(__real_, symbol));                                 \
    }
WRAP_LOADER(SNAPSHOT, SnapshotLoadPlan, snapshot)
WRAP_LOADER(INCREMENT, AofReplayPlan, increment)
extern "C" void __real__ZdlPvm(void*, size_t);
extern "C" void __wrap__ZdlPvm(void* p, size_t n) {
    snapshot.observe(p);
    increment.observe(p);
    __real__ZdlPvm(p, n);
}

extern "C" void __real__ZN4tomo20cfgfix_process_readyEv();
extern "C" void __wrap__ZN4tomo20cfgfix_process_readyEv() {
    if (want("plans"))
        std::fprintf(stderr, "plans held=%d/%d freed=%d/%d\n", int(snapshot.held.load()),
                     int(increment.held.load()), snapshot.passed(), increment.passed());
    __real__ZN4tomo20cfgfix_process_readyEv();
}
extern "C" int __real_fsync(int);
extern "C" int __wrap_fsync(int fd) {
    struct stat st{};
    if (!fstat(fd, &st) && want(S_ISDIR(st.st_mode) ? "parent" : "temporary")) {
        std::fprintf(stderr, "injected sync error\n");
        errno = EIO;
        return -1;
    }
    return __real_fsync(fd);
}
extern "C" int __real_bind(int, const sockaddr*, socklen_t);
extern "C" int __wrap_bind(int fd, const sockaddr* addr, socklen_t n) {
    static std::atomic<unsigned> calls{};
    if (want("listener") && addr->sa_family == AF_INET && ++calls == 2) {
        std::fprintf(stderr, "injected bind error\n");
        errno = EADDRINUSE;
        return -1;
    }
    return __real_bind(fd, addr, n);
}
extern "C" int __real_pthread_setaffinity_np(pthread_t, size_t, const cpu_set_t*);
extern "C" int __wrap_pthread_setaffinity_np(pthread_t t, size_t n, const cpu_set_t* cpus) {
    static std::atomic<bool> failed{};
    const bool worker = ::gettid() != ::getpid();
    if (want("readback") && worker && !failed.exchange(true)) {
        std::fprintf(stderr, "injected pin success without affinity change\n");
        return 0;
    }
    if (((want("pin") && worker) || (want("reserve") && !worker)) && !failed.exchange(true)) {
        std::fprintf(stderr, "injected pin error\n");
        return EINVAL;
    }
    return __real_pthread_setaffinity_np(t, n, cpus);
}
extern "C" int __real_io_uring_enable_rings(io_uring*);
extern "C" int __wrap_io_uring_enable_rings(io_uring* ring) {
    if (want("ring")) {
        std::fprintf(stderr, "injected ring error\n");
        return -ENOMEM;
    }
    return __real_io_uring_enable_rings(ring);
}
int tomokv_multidb_main(int, char**);
int main(int argc, char** argv) {
    if (want("project129")) {
        auto times = std::make_unique<ScriptTimeState>();
        static_assert(std::extent_v<decltype(ScriptTimeState::active)> == kMaxThreads + 1);
        times->active[kMaxThreads - 1].store(1);
        times->active[kMaxThreads].store(2);
        if (times->active[kMaxThreads - 1] != 1) std::abort();
    }
    return tomokv_multidb_main(argc, argv);
}
