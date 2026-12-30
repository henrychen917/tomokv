// Small driver over the existing production concurrency fixture. Keep rebuilds
// of this change's schedules independent of the fixture's other test instantiations.
#define TOMO_CORE_CONCURRENCY_EMBED
#include "core_concurrency_unit.cc"
template tomo::IoLoop::DispatchResult tomo::IoLoop::parse_and_dispatch<true, 0>(tomo::Client*);
int main(int argc, char** argv) {
    using T = tomo::CoreConcurrencyTest;
    T::require(argc == 2, "select one strictfix witness");
    T::require(tomo::command_registry_init(false, true, true), "strictfix command registry");
    T::rl12strictfix_all(argv[1]);
    std::puts("PASS rl12strictfix");
}
