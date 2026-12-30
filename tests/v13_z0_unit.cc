#include "src/core/config.h"
#include <cstdio>
#include <string>
#include <unistd.h>

using namespace tomo;

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "inventory") {
        for (const auto& spec : process_configs)
            std::printf("%s\t%s\t%s\t%s%s\n", spec.name,
                        spec.inert_only ? "Inert" : cfg_process_ignored(spec) ? "Stored" : "Active",
                        spec.value, spec.immutable ? "Boot/GET" : "Live", spec.hidden ? "; hidden" : "");
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "help") {
        Config cfg;
        ConfigParseState state;
        return parse_config_args({"--help"}, cfg, state, 2, "test") != kConfigHelp;
    }
    unsigned failed = 0, checks = 0;
    for (auto name : {"pass-requests", "uring-recv-ring", "wb-policy", "wb-small-pipe",
                      "wb-complete-wait-us", "wb-complete-visits", "accept-balance",
                      "net-incoming-cpu", "net-busy-poll-us", "net-prefer-busy-poll",
                      "key-lb-damping", "embed-budget"}) {
        for (auto value : {"0", "1", "2", "-1", "16", "5000"}) {
            const auto flag = std::string("--") + name;
            Config cli, file;
            ConfigParseState cs, fs;
            char path[] = "build/z0-XXXXXX";
            FILE* f = fdopen(mkstemp(path), "w");
            if (!f) return 2;
            std::fprintf(f, "%s %s\n", name, value);
            std::fclose(f);
            std::vector<std::string> words;
            std::vector<size_t> ends;
            bool loaded = load_conf_file(path, words, &ends);
            unlink(path);
            bool rejected = !loaded || parse_config_file(words, ends, file, fs, "test") == kConfigError;
            bool refused = parse_config_args({flag.c_str(), value}, cli, cs, 2, "test") == kConfigError;
            checks += 2;
            failed += !refused + !rejected;
            if (!rejected || !refused)
                std::printf("accepted %s %s cli=%d file=%d\n", name, value, !refused, !rejected);
        }
    }
    for (auto option : {"--acllog-max-len", "--tracking-table-max-keys", "--slowlog-max-len"}) {
        for (auto value : {"0", "9223372036854775807", "9223372036854775808", "-1"}) {
            Config cfg;
            ConfigParseState state;
            bool accepted = parse_config_args({option, value}, cfg, state, 2, "test") == kConfigParsed;
            bool valid = !std::strcmp(value, "0") || !std::strcmp(value, "9223372036854775807");
            failed += valid != accepted;
            ++checks;
        }
    }
    std::printf("%u parser checks, %u failures, Config=%zu\n", checks, failed, sizeof(Config));
    return failed != 0;
}
