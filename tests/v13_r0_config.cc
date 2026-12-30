// Run just c1's file/CLI parsers and placement. Never enter main or open a listener.
#include "src/core/config.h"
#include "src/core/placement.h"
#include <cstdio>
#include <sched.h>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    using namespace tomo;
    Config cfg;
    ConfigParseState st;
    std::vector<std::string> store;
    std::vector<size_t> ends;
    std::vector<ConfigFileLine> lines;
    int result;
    if (argc == 3 && std::string(argv[1]) == "file") {
        if (!load_conf_file(argv[2], store, &ends, &lines)) return 1;
        result = parse_config_file(store, ends, cfg, st, "r0", &lines);
    } else {
        result = parse_config_args(std::vector<const char*>(argv + 1, argv + argc),
                                   cfg, st, 2, "r0");
    }
    if (result != kConfigParsed) return result;
    if (validate_config(cfg) != kConfigParsed) return 1;
    Topology topology;
    Placement p;
    cpu_set_t allowed;
    if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0) return 2;
    std::string cpus;
    unsigned found = 0;
    for (int cpu = 0; cpu < CPU_SETSIZE && found < 8; ++cpu) {
        if (!CPU_ISSET(cpu, &allowed)) continue;
        if (found++) cpus += '+';
        cpus += std::to_string(cpu);
    }
    if (found != 8 || !topology.declare(cpus.c_str()) || cfg.thread_mode != ThreadMode::Fused ||
        !p.build_fused(topology, cfg.place) || p.total_threads() != 8 ||
        p.ex_threads() != p.ifid_threads() || p.ex_threads().size() != 8)
        return 2;
    for (uint32_t i = 0; i < p.total_threads(); ++i) {
        if (p.ex_threads()[i] != i) return 2;
        std::printf("%s%d", i ? "," : "", p.cpu_of_thread(i));
    }
    const unsigned count = cfg.shards == Config::kShardsAuto
                               ? cfg_default_shards(p.total_threads())
                               : cfg.shards;
    if (!p.assign_shard_homes(count, cfg.shard_home)) return 3;
    std::printf(" shards=%u pin=%d", count, int(cfg.pin_threads));
    for (unsigned sid = 0; sid < count; ++sid)
        std::printf(" %u", p.shard_home(sid));
    std::printf(" rl=%u client=%u reorder=%u atomic=%u key=%u incoming=%u\n",
                cfg.read_local, cfg.client_lb, cfg.reorder, cfg.atomic, cfg.key_lb,
                unsigned(cfg.pin_threads));
}
