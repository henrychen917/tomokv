// Run the eight original serverless schedules on the shared fixture.
#define main f2_unused_core_main
#include "tests/core_concurrency_unit.cc"
#undef main

int main() {
    using Fixture = tomo::CoreConcurrencyTest;
    Fixture::require(tomo::command_registry_init(false), "command registry");
    for (bool r7 : {false, true}) {
        for (bool frame : {false, true}) Fixture::hang12_cycle(frame, r7);
        for (bool gate : {false, true}) Fixture::hang12_head(gate, r7);
    }
    std::puts("PASS hang12 cycles=4 heads=4");
}
