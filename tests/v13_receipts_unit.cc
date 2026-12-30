// Receipts card, serverless half: who completes a held reply, with what, and when.
// v13_receipts_live.py drives the same through real connections. Also compiled against T0.
#include "src/persist/aof.cc"
#include <thread>
#define V13_LOG_CASES "v13_receipts_cases.inc"
#include "v13_writer_fixture.h"

namespace tomo {
struct CoreConcurrencyTest {
    static void init(PersistFixTest& f) {
        auto& s = f.server;
        PersistFixTest::place_owners(s.topo_, s.placement_);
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

int main() {
    using namespace tomo;
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    require(command_registry_init(false), "command registry");
    const auto run = [](auto body) {
        PersistFixTest f;
        CoreConcurrencyTest::init(f);
        body(f);
    };
    for (bool blocked : {false, true}) run([&](PersistFixTest& f) { f.insertion(blocked); });
    run([](PersistFixTest& f) { f.failure(); });
    run([](PersistFixTest& f) { f.decider_alone(); });
    run([](PersistFixTest& f) { f.own_fragment(); });
#ifndef V13_RECEIPTS_BASE
    run([](PersistFixTest& f) { f.stranger(); });
    run([](PersistFixTest& f) { f.marker_first(); });
    run([](PersistFixTest& f) { f.own_positions(); });
    run([](PersistFixTest& f) { f.marker_covers(); });
#endif
    for (auto next : {AppendFsyncPolicy::Everysec, AppendFsyncPolicy::No})
        run([&](PersistFixTest& f) { f.downgrade(next); });
    return failures != 0;
}
