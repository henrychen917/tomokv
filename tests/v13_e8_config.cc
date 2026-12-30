// Percentage slack cannot override a missing or losing prefix on a restart.
#include "src/core/config.h"
#include <cstdio>
int main() {
    using namespace tomo;
    bool ok = true;
    for (const char* value : {"0","25","100"}) {
        Config cfg;
        ConfigParseState state;
        const auto answer = parse_config_args({"--embed-budget",value},cfg,state,2,"e8");
        ok &= answer == kConfigError;
    }
    std::puts(ok ? "PASS removed embedding override" : "FAIL percentage override accepted");
    return !ok;
}
