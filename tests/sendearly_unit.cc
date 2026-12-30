#include "src/cmd/long_yield.h"
#include "src/core/long_yield_budget.h"
#include <cstdio>
#include <cstdlib>
static void require(bool ok, const char* message) {
    if (!ok) { std::fprintf(stderr, "FAIL sendearly: %s\n", message); std::exit(1); }
}
struct FakeRing {
    unsigned prepared = 1, submitted = 0, reaps = 0;
    uint64_t* clock = nullptr;
    uint64_t cost = 0;
    unsigned sq_ready() const { return prepared; }
    int submit_and_reap() { if (clock) *clock += cost; ++reaps; unsigned n = prepared; submitted += n; prepared = 0; return n; }
};
int main() {
    for (bool pending : {false, true}) {
        FakeRing ring;
        tomo::LongYieldDiagnostics diagnostics;
        if (pending) {
            tomo::submit_before_long(ring, diagnostics, [] { return uint64_t(0); });
            uint64_t clock = 0;
            unsigned units = 0;
            const auto result = tomo::long_yield_service(0, 0,
                [&] { return clock; },
                [&] {
                    require(ring.submitted == 1U,
                            "prepared entry must precede first long unit before service");
                    ++units; ++clock; return true;
                }, [&] { return units == 0; }, [] { return false; }, 2);
            require(result.slices == 1, "one actual long service unit ran");
        }
        require(diagnostics.early_submit_rotations == unsigned(pending), "rotation counter");
        require(diagnostics.early_submit_entries == unsigned(pending), "entry counter");
        ring.submit_and_reap(); // ordinary later phase always requests completion work
        require(ring.submitted == 1, "ordinary submit drains pre-service entry");
        ring.prepared = 1;
        ring.submit_and_reap();
        require(ring.submitted == 2, "ordinary submit drains later entries"); // subsequent entries are not stranded
    }
    FakeRing epoll; epoll.prepared = 0;
    tomo::LongYieldDiagnostics d;
    tomo::submit_before_long(epoll, d, [] { return uint64_t(0); });
    require(epoll.reaps == 0, "epoll has no early entry");
    // Compare two placements: the baseline pays the same send in the previous submit phase;
    // early submission pays it just before this service. Visible work exposes S, the guarantee.
    for (uint64_t cost : {uint64_t(20), uint64_t(80)}) {
        uint64_t guarantees[2]{};
        for (bool enabled : {false, true}) {
            uint64_t clock = 0;
            FakeRing ring; ring.clock = &clock; ring.cost = cost;
            tomo::LongYieldDiagnostics diagnostics;
            if (!enabled) ring.submit_and_reap();
            clock += 10; // identical other short work since previous service end
            const uint64_t before = clock;
            const uint64_t early = enabled ? tomo::submit_before_long(ring, diagnostics,
                                                           [&] { return clock; }) : 0;
            const auto service = tomo::long_yield_service(before + early, 50,
                [&] { return clock; }, [&] { clock += 10; return true; },
                [] { return true; }, [] { return true; }, 2);
            guarantees[enabled] = service.elapsed;
            require(diagnostics.early_submit_ns == (enabled ? cost : 0), "entry time diagnostic");
            require(service.gave_way == 1, "visible short work ends guaranteed service");
        }
        require(guarantees[0] == guarantees[1], "equal send cost must preserve guaranteed service");
        require(guarantees[0] == cost + 10, "S is guaranteed, the time of everything else");
    }
    std::puts("PASS sendearly order, accounting, no-long, later entries, epoll");
}
