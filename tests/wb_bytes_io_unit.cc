// Permanent per-IO INFO counters, without a listener, socket or worker loop.
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <memory>
#include <sched.h>
#include "src/core/io_loop.h"
namespace tomo {
struct CoreConcurrencyTest {
    static void check(bool ok, const char* message) {
        if (!ok) { std::fprintf(stderr, "FAIL wbbytes IO: %s\n", message); std::exit(1); }
    }
    static void run() {
        check(command_registry_init(false), "registry");
        auto server = std::make_unique<Server>();
        cpu_set_t cpus;
        CPU_ZERO(&cpus);
        check(sched_getaffinity(0, sizeof cpus, &cpus) == 0, "affinity");
        int cpu = 0;
        while (cpu < CPU_SETSIZE && !CPU_ISSET(cpu, &cpus)) ++cpu;
        const std::string domain = std::to_string(cpu);
        check(server->topo_.declare(domain.c_str()), "topology");
        check(server->placement_.build_fused(server->topo_, nullptr), "placement");
        Config config;
        config.thread_mode = ThreadMode::Fused;
        config.enable_debug_command = DebugCommandMode::Yes;
        config.shards = 1;
        config.save.clear();
        check(server->init(config), "serverless state");
        IoLoop loop;
        loop.srv_ = server.get();
        loop.self_ = &server->thread(0);
        loop.cache_writeback_config();
        std::string info;
        for (auto reason : {wb_rule::Reason::Complete, wb_rule::Reason::Half,
                            wb_rule::Reason::Units, wb_rule::Reason::Large,
                            wb_rule::Reason::Single, wb_rule::Reason::Deferred,
                            wb_rule::Reason::Other, wb_rule::Reason::Held}) loop.wb_note_reason(reason);
        server->wb_byte_stats(info);
        for (const char* name : {"wb_served_complete", "wb_served_half", "wb_served_units",
                                 "wb_served_large", "wb_served_single", "wb_visits_deferred",
                                 "wb_served_other", "wb_served_held"})
            check(info.find(std::string(name) + ":1\r\n") != std::string::npos, "INFO counter");
        server->wb_policy_info(info);
        check(info.find("wb_bytes_") == std::string::npos, "study settings removed");
        std::puts("PASS wbbytes IO");
    }
};
}
int main() { tomo::CoreConcurrencyTest::run(); }
