#define TOMO_CORE_CONCURRENCY_EMBED
#include "tests/core_concurrency_unit.cc"
int main(int argc, char** argv) {
    tomo::CoreConcurrencyTest::require(tomo::command_registry_init(false), "registry initialization");
    using T = tomo::CoreConcurrencyTest;
    const std::string row = argc > 1 ? argv[1] : "all";
    if (row == "all" || row == "counter") T::cmdtax_counter();
    if (row == "all" || row == "limits") {
        T::cmdtax_limits<false>();
        T::cmdtax_limits<true>();
        T::cmdtax_soft_limit<false>();
        T::cmdtax_soft_limit<true>();
    }
    if (row == "all" || row == "slowlog") {
        T::cmdtax_slowlog<false>();
        T::cmdtax_slowlog<true>();
    }
    if (row == "all" || row == "local") T::cmdtax_local_off();
    if (row == "all" || row == "retire") {
        T::cmdtax_retire_limit<false>();
        T::cmdtax_retire_limit<true>();
    }
    if (row == "all" || row == "scope") T::cmdtax_r7_scope();
    if (row == "all") {
        T::cmdtax_names();
        T::slowlog_completion<false>();
        T::slowlog_completion<true>();
    }
    std::puts("PASS cmdtax");
}
