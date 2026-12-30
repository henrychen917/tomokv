// The same CLI fixture runs on T0 and the isolated B5 auto study.
// Keep release c1 grammar until Z0. No workers or timing.
#include "src/core/config.h"
#include <cassert>
#include <cstdio>
#include <cstring>

namespace tomo {
#ifdef TOMO_B5_MERIT
int64_t zc_boot_request = -1;
#endif
}

int main(int argc, char**) {
    using namespace tomo;
    Config cfg;
    ConfigParseState state;
    auto parse = [&](const char* text) {
        return parse_config_args({"--zc-min", text}, cfg, state, 2, "b5");
    };
    for (const char* text : {"0", "1", "1280", "1536", "1792", "4294967295"}) {
        assert(parse(text) == kConfigParsed && cfg.zc_min == std::strtoull(text, nullptr, 10));
#ifdef TOMO_B5_MERIT
        assert(zc_boot_request == cfg.zc_min);
#endif
    }
    for (const char* text : {"4294967296", "-2", "18446744073709551616", "", "bad"})
        assert(parse(text) == kConfigError);
    const bool automatic = parse("-1") == kConfigParsed;
    std::printf("positive, zero and rejected ranges passed, auto=%d\n", automatic);
    if (argc > 1) {
        if (!automatic) return 1;
#ifdef TOMO_B5_MERIT
        assert(zc_boot_request == -1);
        assert(parse("0") == kConfigParsed && zc_boot_request == 0);
        assert(parse("-1") == kConfigParsed && zc_boot_request == -1);
        assert(parse("4294967295") == kConfigParsed && zc_boot_request == UINT32_MAX);
#endif
    } else assert(!automatic);
}
