// Held storage FIFO and membership, replacing the retired quota/carry queues.
#include "src/core/reorder_held.h"
#include "src/net/conn.h"
#include <cstdio>
#include "held_order_check.h"
namespace tomo {
void multi_session_destroy(MultiSession* s) {
    if (s) std::abort();
}
}
namespace {
void require(bool yes, const char* what) {
    if (!yes) {
        std::fprintf(stderr, "FAIL held storage: %s\n", what);
        std::exit(1);
    }
}
}
int main() {
    using namespace tomo;
    using namespace tomo::r7;
    auto held = std::make_unique<HeldOwner>();
    Client clients[8]{Client(-1), Client(-1), Client(-1), Client(-1),
                      Client(-1), Client(-1), Client(-1), Client(-1)};
    require(held->capacity == kHeldCap && !held->grown_queue, "initial storage is embedded");
    // Queue entries retain borrowed tasks; do not execute or recycle these fixtures.
    unsigned grows = 0;
    for (unsigned i = 0; i < 512; ++i) {
        if (i == 128)
            for (unsigned j = 0; j < 64; ++j) {
                auto e = held->take(0);
                require(e.task.op_id == j, "initial FIFO");
            }
        const auto cap = held->capacity;
        const bool full = held->size == cap;
        require(held->make_room() && held->capacity == (full ? 2 * cap : cap),
                "double only when full");
        if (full) {
            ++grows;
            check_held_order(*held, clients, i > 128 ? 64 : 0, i, 1, require);
        }
        held->push(Task{&clients[i % 8], i, -1, nullptr}, i + 1);
    }
    require(held->capacity == 512 && held->counts[HeldGrows] == grows && grows > 0,
            "only a full hold grows");
    for (auto& client : clients)
        require(held->contains(&client), "membership survives wrapped growth");
    for (unsigned i = 64; i < 512; ++i) {
        auto e = held->take(0);
        require(e.task.op_id == i && e.since == i + 1, "growth unwraps FIFO with timestamps");
    }
    for (auto& client : clients) require(!held->contains(&client), "last take erases membership");
    require(held->capacity == 512, "ordinary take does not release storage");
    held->release_empty();
    require(held->capacity == kHeldCap && !held->grown_queue && held->counts[HeldShrinks] == 1,
            "empty service releases overflow storage");
    std::puts("PASS held storage: lazy growth, wrapped FIFO, membership, empty release");
}
