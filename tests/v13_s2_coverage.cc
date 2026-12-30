// Offline census of deterministic synthetic service. No clocks, requests,
// server objects or hidden work in the release sampler.
#include "src/core/cost_table.h"
#include <array>
#include <cstdio>

namespace {
using namespace tomo::cost;
struct Row {
    unsigned starts{}, dear{}, selected{}, censored{}, hits{}, misses{}, age{};
    int64_t total{}, observed{}, missed{};
};
constexpr auto classes = unsigned(State::Protected)+1;
constexpr const char* patterns[] = {"cheap-first","cheap-last","alternating","periodic","middle-only"};
bool expensive(unsigned pattern, unsigned fill, unsigned pos, unsigned unit) {
    switch (pattern) {
        case 0: return pos >= (fill+1)/2;
        case 1: return pos < (fill+1)/2;
        case 2: return (unit*fill+pos)%2;
        case 3: return (unit*fill+pos)%(B-1) == 0;
        default: return pos == fill/2;
    }
}
void examine(unsigned worker, FILE* report) {
    Sampler draw(worker);
    std::array<History,B> sampled{}, full{};
    std::array<unsigned,B> last{};
    unsigned starts = 0, selected = 0, censored = 0, missed = 0;
    unsigned strata = 0, zero = 0, disagreements = 0, units = 0;
    int64_t service = 0, observed = 0, omitted = 0;
    for (unsigned pattern = 0; pattern < std::size(patterns); ++pattern) {
        // Carry the unfinished drawing block and histories through both
        // authority changes and unit boundaries. Generation affects delivery.
        for (unsigned fill = 1; fill <= B; ++fill) {
            Row rows[B][classes][B]{};
            unsigned generation = 1+pattern*B+fill;
            for (unsigned unit = 0; unit < B*B+1; ++unit) {
                const unsigned shape = unit%B;
                const auto threshold = B * ((unit/B)%2 ? 8u : 1u);
                auto& history = sampled[shape];
                const auto admitted = history.state;
                ++units;
                for (unsigned pos = 0; pos < fill; ++pos) {
                    auto& r = rows[shape][unsigned(admitted)][pos];
                    const bool selected_here = draw.select();
                    ++starts; ++r.starts;
                    const bool dear = expensive(pattern,fill,pos,unit);
                    const unsigned ns = dear ? threshold : threshold/B;
                    r.dear += dear;
                    service += ns;
                    r.total += ns;
                    full[shape].observe(ns,threshold);
                    // Censor the first straddling unit of each generation.
                    // The selected position is consumed in either case.
                    if (selected_here) {
                        ++selected;
                        ++r.selected;
                        if (!unit) { ++censored; ++r.censored; }
                        else {
                            last[shape] = starts;
                            history.observe(ns,threshold);
                            r.observed += ns;
                            observed += ns;
                            r.hits += dear;
                        }
                    }
                    if (dear && (!selected_here || !unit)) {
                        ++r.misses;
                        ++missed;
                        r.missed += ns;
                        omitted += ns;
                    }
                    r.age = std::max(r.age,starts-last[shape]);
                    disagreements += history.state != full[shape].state;
                    if (starts%B == 0 && selected != starts/B) std::abort();
                }
            }
            for (unsigned shape = 0; shape < B; ++shape)
                for (unsigned state = 0; state < classes; ++state)
                    for (unsigned pos = 0; pos < fill; ++pos) {
                        const auto& r = rows[shape][state][pos];
                        if (!r.starts) continue;
                        if (r.misses+r.hits != r.dear || r.hits+r.censored > r.selected) std::abort();
                        ++strata;
                        zero += r.dear && !r.hits;
                        if (report) std::fprintf(report,
                            "%u\t%u\t%s\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%ld\t%ld\t%ld\n",
                            worker,generation,patterns[pattern],shape,state,fill,pos,r.starts,
                            r.dear,r.selected,r.censored,r.hits,r.age,r.total,
                            B*r.observed-r.total,r.missed);
                    }
        }
    }
    if (selected < starts/B || selected > (starts+B-1)/B || !zero || !censored || !disagreements) std::abort();
    std::printf("synthetic worker=%u starts=%u selected=%u censored=%u units=%u strata=%u "
                "zero-dear-hits=%u missed-dear=%u missed-ns=%ld service-ns=%ld "
                "signed-error-ns=%ld class-disagreements=%u\n",
                worker,starts,selected,censored,units,strata,zero,missed,omitted,
                service,B*observed-service,disagreements);
}
}
int main(int argc, char** argv) {
    FILE* report = nullptr;
    if (argc == 2) {
        report = std::fopen(argv[1],"w");
        if (!report) return 1;
        std::fputs("worker\tgeneration\torder\tshape\tclass_at_gather\tfill\tposition\tstarts\tdear"
                   "\tselected\tcensored\thits_dear\tmax_age_starts\tall_ns\tsigned_error_ns\tmissed_dear_ns\n",report);
    }
    for (unsigned worker : {0u,1u}) examine(worker,report);
    return report && std::fclose(report) != 0;
}
