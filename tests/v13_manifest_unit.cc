// Manifest card, serverless half. v13_manifest_live.py drives the files and the stops.
// Compiled against the T0 source for the before run: nothing here needs a member T0 lacks.
#include "src/persist/aof.cc"
#include "src/core/cfgfix.h"
#include <functional>
#include <thread>

namespace {
std::function<void()> at_clock;  // runs once, inside the next clock read of aof.cc
}
extern "C" int __real_clock_gettime(clockid_t, timespec*);
extern "C" int __wrap_clock_gettime(clockid_t id, timespec* out) {
    if (at_clock) std::exchange(at_clock, nullptr)();
    return __real_clock_gettime(id, out);
}

#define V13_LOG_CASES "v13_manifest_cases.inc"
#include "v13_writer_fixture.h"

namespace tomo {
struct CoreConcurrencyTest {
    // Two owners without threads. The log is left to the fixture.
    static void init(PersistFixTest& f) {
        auto& s = f.server;
        cpu_set_t allowed;
        require(!sched_getaffinity(0, sizeof(allowed), &allowed), "owner affinity");
        std::string cpu[2];
        unsigned count = 0;
        for (int id = 0; id < CPU_SETSIZE && count < 2; ++id)
            if (CPU_ISSET(id, &allowed)) cpu[count++] = std::to_string(id);
        require(count == 2, "two allowed CPUs");
        const auto domain = cpu[0] + "+" + cpu[1];
        const auto placement = "ifid@" + cpu[0] + ",ifid@" + cpu[1];
        require(s.topo_.declare(domain.c_str()) &&
                    s.placement_.build_fused(s.topo_, placement.c_str()), "owner placement");
        Config cfg;
        cfg.shards = 2;
        cfg.databases = 1;
        cfg.net_io = NetIoEngine::Epoll;
        cfg.read_local = cfg.key_lb = cfg.client_lb = 0;
        cfg.save.clear();
        require(s.init(cfg), "serverless owners");
        g_ring_epoll_mode = true;
        require(f.ring.init(8), "epoll wake");
    }
};
}

int main(int argc, char**) {
    using namespace tomo;
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    PersistFixTest f;
    CoreConcurrencyTest::init(f);
    if (argc > 1) {
        f.enable_race();
    } else {
        f.busy_start();
        PersistFixTest{}.settings_pair();
    }
    return failures != 0;
}
