#define main store_regression_original_main
#include "store_regression.cc"
#undef main
#include "v13_e8_fit_fixture.h"

int main(int argc, char** argv) {
    using namespace fit_fixture;
    const bool missing_cap = argc == 2 && !std::strcmp(argv[1], "missing");
    const bool no_premium = argc == 2 && !std::strcmp(argv[1], "failed");
    require(argc == 1 || missing_cap || no_premium, "known control");
    for (bool armed : {false, true}) {
        for (unsigned ns : {0u, 1u}) {
            if (kSingleDatabase && ns) continue;
            for (unsigned k : {1u, 8u, 16u, 254u, 255u, 4096u})
                for (bool ttl : {false, true}) {
                    const std::string name(k, 'k');
                    const Slice key(name.data(), k, ns);
                    const size_t header = 8 + k + (ns || k >= 255 ? 4 : 0) + (ttl ? 8 : 0);
                    constexpr unsigned end = 1024;
                    FlatStore store(16);
                    arm(store, armed);
                    for (int limit : {0, 1, 2}) {
                        store.configure_maxmemory(limit, limit == 1 ? UINT64_MAX : 0,
                                                  MaxmemoryPolicy::NoEviction, 5);
                        for (unsigned n : {0u, 1u, end ? end - 1 : 0u, end, end + 1, 192u,
                                           193u, 256u, 512u, 513u, 1024u, 1025u}) {
                            const std::string bytes(n, 'v');
                            auto* o = store.make_set_string(key, Slice(bytes), -1, ttl);
                            require(o, "construction");
                            const auto two = usable(header + 8) + usable(n);
                            bool embedded = o->encoding() == Enc::Raw;
#ifdef TOMO_EMBEDBUDGET_NEG_IGNORE
                            if (missing_cap) embedded = 4 * usable(header + n) <= 5 * two;
                            if (no_premium) embedded = n <= 1024 && usable(header + n) <= two;
#endif
                            require(embedded == fits(n), "the length decides");
                            require(o->str_value() == Slice(bytes) && o->has_ttl_slot() == ttl,
                                    "value and reserved deadline");
                            require(4 * kvobj_size(o) <= 5 * two,
                                    "at most one quarter premium");
                            store.discard_set_value(o);
                        }
                    }
                }
        }
    }
    std::puts("embedbudget: PASS");
}
