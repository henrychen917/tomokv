// No sockets or workers: mapping, emitted cBPF, ABI-error and boot grammar checks.
#include "src/net/napi.h"
#include "src/core/config.h"
#include <cassert>
#include <cstdio>
#include <numeric>

using namespace tomo;

static uint32_t select_cpu(const std::vector<sock_filter>& code, uint32_t cpu) {
    uint32_t accumulator = 0;
    for (size_t pc = 0; pc < code.size(); ++pc) {
        const auto& op = code[pc];
        if (op.code == (BPF_LD | BPF_W | BPF_ABS)) {
            assert(op.k == static_cast<uint32_t>(SKF_AD_OFF + SKF_AD_CPU));
            accumulator = cpu;
        } else if (op.code == (BPF_JMP | BPF_JEQ | BPF_K))
            pc += accumulator == op.k ? op.jt : op.jf;
        else {
            assert(op.code == (BPF_RET | BPF_K));
            return op.k;
        }
    }
    assert(false && "selector fell off end");
    return 0;
}

static void mapping(std::vector<int> cpus, std::vector<int> l3, std::vector<int> expected) {
    auto map = napi_cpu_map(cpus, l3);
    assert(map == expected);
    auto code = napi_selector(map);
    assert(code.size() <= 4096);
    for (size_t cpu = 0; cpu < expected.size(); ++cpu)
        assert(select_cpu(code, cpu) == static_cast<uint32_t>(expected[cpu]));
    assert(select_cpu(code, UINT32_MAX) == UINT32_MAX);
    assert(select_cpu(code, expected.size()) == UINT32_MAX);
}

static int parse(std::vector<const char*> args, Config& cfg) {
    ConfigParseState state;
    FILE* quiet = std::tmpfile();
    assert(quiet);
    int rc = parse_config_args(args, cfg, state, 2, "napi-unit", nullptr, quiet);
    std::fclose(quiet);
    return rc;
}

int main() {
    static_assert(sizeof(Config) == 624);
    static_assert(offsetof(Config, tls_cert_file) - offsetof(Config, tls_port) == 8);
    mapping({}, {0, 0, 1, 1}, {-1, -1, -1, -1});
    mapping({3, 0}, {0, 0, 1, 1, 2}, {1, 1, 0, 0, -1});
    mapping({3, 0, 1}, {0, 0, 1, 1}, {1, 2, 0, 0});  // exact wins over earlier peer
    mapping({1, 1, 3}, {0, 0, 1, 1}, {0, 0, 2, 2});  // multiple listeners per owner
    mapping({1}, {-1, -1, -1}, {-1, 0, -1});          // missing sysfs does not alias
    mapping({-1, 9999, 2}, {0, 0, 0, -1}, {2, 2, 2, -1});
    std::vector<int> topology(1024, -1), expected(1024, -1);
    // Simulated Bergamo L3 includes SMT siblings outside the server's affinity.
    for (int cpu = 0; cpu < 256; ++cpu) topology[cpu] = (cpu % 128) / 8;
    auto map = napi_cpu_map(std::vector<int>{7, 0, 64}, topology);
    assert(map[0] == 1 && map[7] == 0 && map[128] == 0 && map[135] == 0);
    assert(map[64] == 2 && map[192] == 2 && map[8] == -1);
    std::iota(topology.begin(), topology.end(), 0);
    std::vector<int> cpus(1024);
    std::iota(cpus.rbegin(), cpus.rend(), 0);
    for (int cpu = 0; cpu < 1024; ++cpu) expected[cpu] = 1023 - cpu;
    mapping(cpus, topology, expected);  // jumps remain valid above 8-bit offsets

    Config cfg;
    assert(cfg.net_incoming_cpu == 1 && !cfg.net_busy_poll_us && !cfg.net_prefer_busy_poll);
    assert(parse({"--net-incoming-cpu", "0"}, cfg) == kConfigParsed && !cfg.net_incoming_cpu);
    assert(parse({"--net-incoming-cpu", "1", "--net-busy-poll-us", "50",
                  "--net-prefer-busy-poll", "1"}, cfg) == kConfigParsed);
    assert(cfg.net_incoming_cpu == 1 && cfg.net_busy_poll_us == 50 && cfg.net_prefer_busy_poll == 1);
    for (const char* flag : {"--net-incoming-cpu", "--net-prefer-busy-poll"})
        for (const char* bad : {"", "-1", "2", "yes", "4294967296"})
            assert(parse({flag, bad}, cfg) == kConfigError);
    for (const char* bad : {"", "-1", "2147483648", "4294967296", "50us"})
        assert(parse({"--net-busy-poll-us", bad}, cfg) == kConfigError);
    assert(parse({"--net-busy-poll-us"}, cfg) == kConfigError);
    assert(parse({"--net-busy-poll-us", "2147483647"}, cfg) == kConfigParsed);
    cfg.pin_threads = false;
    assert(validate_config(cfg) == kConfigError);
    Config file_cfg;
    ConfigParseState file_state;
    std::vector<std::string> tokens{"--net-incoming-cpu", "1", "--net-busy-poll-us", "64",
                                    "--net-prefer-busy-poll", "1"};
    assert(parse_config_file(tokens, {2, 4, 6}, file_cfg, file_state, "napi-unit") == kConfigParsed);
    assert(file_cfg.net_incoming_cpu == 1 && file_cfg.net_busy_poll_us == 64 &&
           file_cfg.net_prefer_busy_poll == 1);
    assert(parse_config_args({"--net-busy-poll-us", "0"}, file_cfg, file_state, 2,
                             "napi-unit") == kConfigParsed && file_cfg.net_busy_poll_us == 0);

    // Zero must not make a registration call even with an invalid descriptor.
    napi_init_io(0, 0, -1, false, 0, true);
    std::string info;
    napi_info(info, 0, true);
    assert(info.find("registered=0,errno=0,busy_poll_us=0,prefer_busy_poll=1") != std::string::npos);
    NapiIncoming captured{0, 0, 0, 77};
    {
        NapiAccept accept(-1, 0, true, &captured);
        captured.cpu = 1;  // admission owns a copy; neither fd nor old storage is consulted later
    }
    info.clear();
    napi_info(info, 0, true);
    assert(info.find("placed_same_cpu=1,placed_same_l3=0,placed_other=0") != std::string::npos);
    assert(info.find("incoming_cpu_errors=0,incoming_napi_errors=0,with_napi=1") != std::string::npos);
    assert(info.find("last_incoming_cpu=0,last_napi_id=77") != std::string::npos);
    napi_init_io(1, 1, -1, true, 25, false);
    info.clear();
    napi_info(info, 1, true);
    assert(info.find("registered=0,errno=9,busy_poll_us=25") != std::string::npos);
    std::puts("PASS napi mapping/cBPF (1024 CPUs), grammar, Config layout, off and errno paths");
}
