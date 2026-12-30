// embed-max decides by the length alone. That one block then takes at most a quarter more memory than
// two, whatever the header and the length are, is what the allocator's classes give (configuration.md).
#include "v13_e8_fit_fixture.h"
#include <cassert>
#include <string>
using namespace tomo;

int main() {
    unsigned premium = 0, less = 0;
    for (uint32_t setting : {0u, 1u, 1024u, 100000u}) {
        fit_fixture::set_embed_max(setting);
        for (uint32_t n = 0; n <= 100001; ++n) assert(string_embeds(n) == (n <= setting));
    }
    for (unsigned ns = 0; ns <= !kSingleDatabase; ++ns)
        for (unsigned k = 0; k <= 512; ++k)
            for (bool ttl : {false, true}) {
                const std::string name(k, 'k');
                const Slice key(name.data(), k, ns);
                const size_t h = 8 + k + (ns || k >= 255 ? 4 : 0) + 8 * ttl;
                for (unsigned n = 0; n <= 5000; ++n) {
                    const auto one = fit_fixture::usable(h + n);
                    const auto two = fit_fixture::usable(h + 8) + fit_fixture::usable(n);
                    assert(4 * one <= 5 * two && good_size(h + n) == one);
                    premium += one > two;
                    less += one < two;
                }
            }
    assert(premium && less > premium);
    std::printf("PASS string layout db0=%d: one block takes more than two for %u headers and lengths, less for %u\n",
                kSingleDatabase, premium, less);
}
