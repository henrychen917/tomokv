// Share the actual production fixture and wrappers; run only concurrent owners.
#define main acceptbalance_single_thread_main
#include "acceptbalance_unit.cc"
#undef main

int main() {
    require(tomo::command_registry_init(false), "command registry");
    tomo::CoreConcurrencyTest::concurrent_landings();
}
