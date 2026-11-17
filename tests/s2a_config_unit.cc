#include "src/core/config.h"
#include "src/cmd/info_compat.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <unistd.h>

int main() {
    std::vector<std::string> storage;
    std::vector<size_t> ends;
    assert(tomo::load_conf_file("tests/redis-7.4.10.conf", storage, &ends));
    tomo::Config cfg;
    tomo::ConfigParseState state;
    FILE* diagnostics = std::tmpfile();
    assert(diagnostics);
    const int saved = ::dup(STDERR_FILENO);
    assert(saved >= 0 && ::dup2(::fileno(diagnostics), STDERR_FILENO) >= 0);
    const int stock_result = tomo::parse_config_file(storage, ends, cfg, state, "s2a");
    std::fflush(stderr);
    assert(::dup2(saved, STDERR_FILENO) >= 0);
    ::close(saved);
    std::rewind(diagnostics);
    std::string warnings;
    char buffer[512];
    while (std::fgets(buffer, sizeof(buffer), diagnostics)) warnings += buffer;
    std::fclose(diagnostics);
    if (stock_result != tomo::kConfigParsed) std::fputs(warnings.c_str(), stderr);
    assert(stock_result == tomo::kConfigParsed);
    assert(warnings == "WARNING: skipped IPv6 bind address ::1 (IPv4 listeners only)\n");
    assert(cfg.process_config_id);
    assert(tomo::process_config_values.at(cfg.process_config_id - 1).skipped_ipv6_binds == 1);
    assert(!std::strcmp(cfg.bind_addr, "127.0.0.1"));
    assert(tomo::cfg_shutdown_timeout(cfg) == 0);
    FILE* quiet = std::tmpfile();
    assert(quiet);
    tomo::Config quiet_cfg;
    tomo::ConfigParseState quiet_state;
    quiet_state.quiet_compatibility_warnings = true;
    assert(tomo::parse_config_args({"--io-threads", "4", "--bind", "127.0.0.1", "-::1"},
                                  quiet_cfg, quiet_state, 1, "s2a", nullptr, quiet) == tomo::kConfigParsed);
    assert(std::ftell(quiet) == 0);
    tomo::cfg_report_compatibility_warnings(quiet_cfg, quiet);
    std::rewind(quiet);
    std::string deferred;
    while (std::fgets(buffer, sizeof(buffer), quiet)) deferred += buffer;
    assert(deferred == "WARNING: ignored Redis option io-threads has a non-default value\n"
                       "WARNING: skipped IPv6 bind address ::1 (IPv4 listeners only)\n");
    std::fclose(quiet);
    const int io = tomo::cfg_process_find(tomo::Slice("io-threads", 10));
    assert(io >= 0);
    auto parse = [](std::initializer_list<const char*> args, tomo::Config& c) {
        tomo::ConfigParseState st;
        return tomo::parse_config_args(args, c, st, 1, "s2a");
    };
    assert(parse({"--io-threads", "4"}, cfg) == tomo::kConfigParsed);
    assert(!std::strcmp(tomo::cfg_process_value(cfg, io), "4"));
    assert(tomo::process_config_values.at(cfg.process_config_id - 1).ignored_options >= 1);
    assert(parse({"--maxmemory-clients", "5%"}, cfg) == tomo::kConfigParsed);
    assert(parse({"--cluster-enabled", "yes"}, cfg) == tomo::kConfigError);
    assert(parse({"--replicaof", "127.0.0.1", "6379"}, cfg) == tomo::kConfigError);
    assert(parse({"--cluster-enabled", "no"}, cfg) == tomo::kConfigParsed);
    assert(parse({"--oom-score-adj-values", "0", "200", "800"}, cfg) == tomo::kConfigParsed);
    assert(parse({"--bind", "127.0.0.1", "-::1"}, cfg) == tomo::kConfigParsed);
    assert(parse({"--bind", "*"}, cfg) == tomo::kConfigParsed);
    assert(!std::strcmp(cfg.bind_addr, "0.0.0.0"));
    assert(parse({"--bind", "-127.0.0.1"}, cfg) == tomo::kConfigParsed);
    assert(parse({"--bind", "invalid"}, cfg) == tomo::kConfigError);
    assert(parse({"--bind", "::1"}, cfg) == tomo::kConfigError);
    assert(parse({"--bind", "127.0.0.1", "127.0.0.2"}, cfg) == tomo::kConfigError);
    assert(parse({"--shutdown-timeout", "30"}, cfg) == tomo::kConfigParsed);
    assert(tomo::cfg_shutdown_timeout(cfg) == 30);
    assert(tomo::cfg_shutdown_deadline(7, 0) == 0);
    assert(tomo::cfg_shutdown_deadline(7, 30) == 30000000007ull);
    assert(parse({"--shutdown-timeout", "-1"}, cfg) == tomo::kConfigError);
    assert(parse({"--shutdown-timeout", "2147483648"}, cfg) == tomo::kConfigError);
    assert(tomo::info_memory_human(0) == "0B");
    assert(tomo::info_memory_human(1024) == "1.00K");
    assert(tomo::info_memory_human(1572864) == "1.50M");
    std::puts("s2a config unit PASS");
}
