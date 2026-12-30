// Linear task-word fold and lazy held storage: no server, timing or ROB scan.
#include "reorderscan_witness.h"
#include "src/core/reorder_held.h"
#include "src/net/conn.h"
#include <cstdio>
#include "held_order_check.h"
namespace tomo {
void multi_session_destroy(MultiSession* s) {
    if (s) std::abort();
}
}
void require(bool yes, const char* what) {
    if (!yes) {
        std::fprintf(stderr, "FAIL held bounds: %s\n", what);
        std::exit(1);
    }
}
int main() {
    using namespace tomo;
    using namespace tomo::r7;
    using namespace r7_scan_witness;
    Client clients[8]{Client(-1), Client(-1), Client(-1), Client(-1),
                      Client(-1), Client(-1), Client(-1), Client(-1)};
    Task batch[32];
    visits = constructions = 0;
    HeldBatchFold fold;
    for (unsigned i = 0; i < 32; ++i) {
        batch[i] = Task{&clients[i % 8], i, ~int32_t(1u), nullptr};
        fold.add(batch, i + 1);
    }
    require(visits == 32, "prefix only once: one task-word visit per gathered task");
    require(constructions == 0, "uniform fold allocated storage");
    require(fold.ranks == 1u && fold.multi, "uniform short evidence");
    // Cold owner construction uses embedded entries. Only the first full hold grows.
    auto held = std::make_unique<HeldOwner>();
    for (unsigned i = 0; i < kHeldCap; ++i) {
        require(held->make_room(), "embedded capacity");
        held->push(Task{&clients[i % 8], i, -1, nullptr}, i);
    }
    require(constructions == 0 && held->capacity == kHeldCap,
            "holds below capacity allocate nothing");
    require(held->make_room() && constructions == 1 && held->capacity == 2 * kHeldCap,
            "only full hold grows");
    check_held_order(*held, clients, 0, kHeldCap, 0, require);
    held->push(Task{&clients[0], kHeldCap, -1, nullptr}, kHeldCap);
    while (held->size) (void)held->take(0);
    held->release_empty();
    std::puts(
        "PASS held bounds: 32 task words, no Op scans or uniform construction, growth on hold");
}
