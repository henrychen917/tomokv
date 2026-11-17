// Deterministic idle-close scheduling: real fences and sweep, no ring or server.
#define TOMO_CORE_CONCURRENCY_EMBED
#define TOMO_CORE_CONCURRENCY_TEST
#include "core_concurrency_unit.cc"

int main() {
    tomo::CoreConcurrencyTest::require(tomo::command_registry_init(true), "registry");
    for (bool kernel : {false, true}) {
        tomo::CoreConcurrencyTest::closefence<false>(kernel);
        tomo::CoreConcurrencyTest::closefence<true>(kernel);
    }
    // Reuse the existing directed post-Done/notification and WATCH teardown proofs.
    // Their wrappers also contain a map-scope cycle fixture requiring the MDB image;
    // these directed functions exercise actual Client lifetime in either image.
    tomo::CoreConcurrencyTest::lifetime();
    tomo::CoreConcurrencyTest::watch_disconnect();
    std::puts("PASS closefence existing post-Done lifetime and WATCH teardown");
}
