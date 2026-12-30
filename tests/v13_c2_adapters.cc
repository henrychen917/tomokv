// Exercise the same RAII brackets as IO periods and nested execution.
// No socket or loop driver. Assertions depend on counts, never clock speed.
#include "src/core/pull_measure.h"
#include <cassert>
#include <cstdio>

using namespace tomo;
using namespace tomo::pull;

static long reads;
extern "C" int __wrap_clock_gettime(clockid_t clock, timespec* result) {
    assert(clock == CLOCK_MONOTONIC);
    *result = {0, ++reads};
    return 0;
}

int main() {
    const unsigned width = rounds::width;
    LoopSignals sig;
    Account account(1);
    {
        Binding bind(&account);
        Period period(sig);
        period.beat(now_ns(), account.route());
        const auto before = reads;
        sig.ops += width;
        assert(reads == before);
        for (unsigned i = 0; i < width; ++i) {
            OwnerSpan turn;
            OwnerSpan nested;
            Member start(0);
            ++sig.ops;
        }
        {
            OwnerSpan turn;
            Retry retry(&sig);
            Member resumed(0, &sig);
        }
        {
            Binding disabled(nullptr);
            OwnerSpan turn;
            Member disabled_member(0);
        }
        {
            // The owner read the clock where its pass ended: the span takes that reading for its
            // end and counts one clock, its start. A nested span has no clock of its own either way.
            OwnerSpan turn;
            OwnerSpan nested;
            nested.end_at(1);
            turn.end_at(now_ns());
        }
        period.beat(now_ns(), account.route());
        const auto& s = account.data();
        assert(s.starts == width && s.owner_tickets == 1 && !s.member_clocks);
        assert(s.owner_clocks == 2*(width+1) + 1 && s.service_clocks == 2*(width+1));
        assert(s.owner_exact == s.shards[0].exact && s.owner_exact <= s.owner_ns);
        assert(s.owner_exact == width+1 && s.owner_ns == 3*(width+1) + 1);
        // Two beats and the owner's own reading at the end of its pass.
        assert(uint64_t(reads) == 3 + s.owner_clocks + s.service_clocks);
        assert(!account.owner_depth && !account.retry);
    }
    assert(!local);
    std::puts("ok no IO sample clocks, nested owners, retry, disabled binding and a borrowed end");
}
