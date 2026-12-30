// Use the TSAN instrumentation boundary to deterministically complete one
// PIN/UNPIN after the first INFO load. Keep this separate from the race test.
#include "src/core/server.h"

namespace {
tomo::Server* volatile target;  // the load hook is inserted after optimization
unsigned hits;
}
extern "C" uint64_t __real___tsan_atomic64_load(const volatile void*, int);
extern "C" uint64_t __wrap___tsan_atomic64_load(const volatile void* address, int order) {
    const auto value = __real___tsan_atomic64_load(address, order);
    if (target && (address == &target->script_keys_armed_ ||
                   address == &target->script_keys_released_) && !hits++) {
        target->note_script_key_armed();
        target->note_script_key_released();
    }
    return value;
}

int main() {
    tomo::Server s;
    if (s.script_intents_live()) return 2;
    s.note_script_key_armed();
    if (s.script_intents_live() != 1) return 2;
    s.note_script_key_released();
    target = &s;
    const auto live = s.script_intents_live();
    target = nullptr;
    if (hits < 2 || s.script_keys_armed() != 2 || s.script_keys_released() != 2 ||
        s.script_intents_live()) return 2;
    std::printf("O.R04 live=%lu, possible range 0..1\n", live);
    return live > 1;
}
