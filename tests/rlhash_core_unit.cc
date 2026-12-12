#define TOMO_CORE_CONCURRENCY_EMBED
#include "core_concurrency_unit.cc"
int main(int argc, char** argv) {
    using T = tomo::CoreConcurrencyTest;
    T::require(tomo::command_registry_init(false, true, true), "rlhash armed registry");
    T::rlhash_all(argc > 1 ? argv[1] : "all");
}
