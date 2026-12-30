// Run the writer's existing enter-failure schedules independently of the
// credit-window cases that precede them in the complete writer unit.
#define main writer_suite_main
#include "v13_writer_unit.cc"
#undef main

int main() {
    using namespace tomo;
    for (bool sync : {false, true}) PersistFixTest{}.control_wait(sync);
    return failures != 0;
}
