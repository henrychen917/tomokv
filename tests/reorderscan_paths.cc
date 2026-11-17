// The actual generated parser, production inbox fold, and held admission.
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
    T::io_dispatch_membership<false, true>(tomo::ThreadMode::Fused, 1);
    T::require(constructions == 0 && visits == 1, "uniform parser allocates nothing and folds one task word");
    visits = constructions = 0;
    T::run<true>(tomo::ThreadMode::Fused, 1, true);
    T::require(visits == 64 && constructions == 0, "mixed production gathers visit each task once");
    T::held_engagement(true);
    std::puts("PASS held production bounds: parser, linear task words, lazy storage, actual bypass");
}
