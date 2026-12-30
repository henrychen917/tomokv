#include "v13_local_fixture.h"
using namespace data_test;

int main() {
    Results results;
    for (unsigned fixed : {64, 512, 4096}) {
        SnapshotPace pace;
        for (int i = 0; i < 64; ++i) {
            const auto grant = pace.work;
            pace.observe(1, UINT64_MAX, 1);
            require(grant == pace.work, "short frame is not a full sample");
            pace.observe(grant, fixed + grant, 1);
            if (i >= 32)
                require(grant >= fixed && grant <= 4 * fixed, "amortize the measured fixed cost");
        }
        results.check(true, "overhead exceeds slack, break-even bytes " + std::to_string(fixed));
    }
    SnapshotPace pace;
    for (int i = 0; i < 64; ++i) pace.observe(pace.work, 10000, 1);
    results.check(pace.work >= kSnapshotChunkBytes / 2, "flat cost cannot collapse the grant");
    // Switch from fixed-cost work to a single large payload, one ns per byte.
    for (int i = 0; i < 32; ++i) pace.observe(pace.work, pace.work, 1000);
    results.check(pace.work > 500 && pace.work <= 1000, "copy turns fit the time budget");
    return results.finish();
}
