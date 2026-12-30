// The generated parser, owner classification and held admission.
#include "reorderscan_witness.h"
#define main inherited_reorder_engagement_main
#include "reorder_engagement_unit.cc"
#undef main
int main(int argc, char** argv) {
    using T = tomo::CoreConcurrencyTest;
    using namespace r7_scan_witness;
    T::require(argc == 2 && std::string(argv[1]) == "post", "expected POST held witness arm");
    T::require(tomo::command_registry_init(false), "registry");
    visits = constructions = 0;
    // The round classifies each task before handing it to the owner. A second fold
    // would repeat that work. Check the probe itself before expecting zero visits.
    tomo::Task probe{};
    tomo::r7::HeldBatchFold{}.add(&probe, 1);
    T::require(visits == 1, "task-word probe armed");
    visits = 0;
    T::io_dispatch_membership<false>(tomo::ThreadMode::Fused, 1);
    T::require(constructions == 0 && visits == 0,
               "uniform dispatch retires without allocation or a second fold");
    visits = constructions = 0;
    T::run<true>(tomo::ThreadMode::Fused, 1, true);
    T::require(visits == 0 && constructions == 0, "mixed production gathers skip the second fold");
    T::held_engagement(true);
    std::puts(
        "PASS held production bounds: parser, linear task words, lazy storage, actual bypass");
}
